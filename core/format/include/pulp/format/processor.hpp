#pragma once

#include <pulp/audio/buffer.hpp>
#include <pulp/midi/buffer.hpp>
#include <pulp/midi/mpe_buffer.hpp>
#include <pulp/midi/ump_buffer.hpp>
#include <pulp/format/editor_host_kind.hpp>
#include <pulp/format/host_track_info.hpp>
#include <pulp/format/runtime_context.hpp>
#include <pulp/format/process_block.hpp>
#include <pulp/runtime/node_abi.hpp>
#include <pulp/state/parameter_event_queue.hpp>
#include <pulp/format/note_name.hpp>
#include <pulp/format/panic.hpp>
#include <pulp/state/store.hpp>
#include <pulp/format/plugin_descriptor.hpp>
#include <pulp/format/prepare_resources.hpp>
#include <pulp/format/process_context.hpp>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

/// Present while Processor::editor_background() exists (the colour a
/// host-embedded editor shows before its document mounts). Downstream code
/// that shims the behaviour for older SDKs can key its removal on this.
#define PULP_FORMAT_HAS_EDITOR_BACKGROUND 1

// Forward-declared, never included: `pulp-wclap-dsp` compiles core/format
// without the data-plane include path (the wasm DSP build has no editor), so
// pulling in value_channel_set.hpp here breaks that target. A pointer return
// needs only the declaration. pulp::view::ValueChannelSet names the same class
// as pulp::dataplane::ValueChannelSet.
namespace pulp::dataplane {
class ValueChannelSet;
}

namespace pulp::state {
class MidiLearnEngine;
}

/// 1 (the default) while Processor still declares the editor hooks that name
/// Pulp's view layer (`create_view()`, `on_view_*`, `settings_sections()`,
/// `active_scripted_ui()`). An SDK whose UI comes from Vellum defines it 0 on
/// pulp-format-core, PUBLIC, so every consumer agrees: those virtuals keep
/// their slots, in the same order, under reserved names, with parameter types
/// that format-core owns and never defines. Processor's vtable layout is then
/// identical in both modes, so a binary built against one header never calls
/// the wrong slot of a Processor built against the other; it reaches a
/// reserved body that returns null or does nothing. The reserved names leave
/// `create_view` free for an integration's own editor hook. Hot reload also
/// refuses a logic library built in the other mode (build_fingerprint.hpp).
#include <pulp/format/legacy_view.hpp>

#if PULP_FORMAT_LEGACY_VIEW
#define PULP_FORMAT_LEGACY_VIEW_NAME(name) name
namespace pulp::view {
class ScriptedUiSession;
class View;
using dataplane::ValueChannelSet;
}
#else
#define PULP_FORMAT_LEGACY_VIEW_NAME(name) reserved_legacy_view_##name##_
// Opaque stand-ins for the reserved slots. Nothing completes them except
// format.cpp's anchor, so nothing outside format-core can make one. Inside
// pulp::format, `view::View` finds these before any pulp::view.
namespace pulp::format::view {
class ScriptedUiSession;
class View;
using ::pulp::dataplane::ValueChannelSet;
} // namespace pulp::format::view

// A pulp-format-core built with Pulp's view layer has the view hooks under
// their plain names, so code compiled with the macro 0 cannot link against it.
// format.cpp built with the macro 0 defines this symbol, and every translation
// unit that includes this header with the macro 0 refers to it, so linking such
// code against the wrong pulp-format-core fails on this name, which says why,
// rather than on a reserved slot.
extern "C" const char pulp_format_core_was_built_with_PULP_FORMAT_LEGACY_VIEW_0;
#if defined(__has_attribute)
#if __has_attribute(used)
[[gnu::used]]
#endif
#endif
static const char* const pulp_format_legacy_view_link_check =
    &pulp_format_core_was_built_with_PULP_FORMAT_LEGACY_VIEW_0;
#endif

namespace pulp::format {

namespace detail {

/// Backing store for the editor→host resize handler (see
/// `Processor::request_editor_resize`). Kept in a side table keyed first by
/// the processor and then by each editor's opaque owner pointer rather than as a
/// `Processor` DATA MEMBER on purpose: `Processor` is a widely-inherited public
/// base, and growing `sizeof(Processor)` breaks every prebuilt library that
/// already constructs a subclass (it crashed `~Processor()` on a mixed
/// old-lib/new-header SDK). A side table keeps the class layout — and therefore
/// the ABI — frozen while still adding the capability. The key is `const void*`
/// (not `const Processor*`) so this block needs no forward declaration of
/// `Processor`, which would otherwise confuse the node-ABI gate's class parser.
/// Access is main-thread in practice; the mutex only guards a stray off-thread
/// teardown. One instance across TUs (inline-function local statics are merged).
inline std::mutex& editor_resize_mutex() {
    static std::mutex m;
    return m;
}
using EditorResizeHandler =
    std::function<bool(uint32_t, uint32_t)>;
struct EditorResizeHandlerEntry {
    EditorResizeHandler handler;
    std::function<bool()> is_active;
};
using EditorResizeHandlerSet =
    std::unordered_map<const void*, EditorResizeHandlerEntry>;

inline std::unordered_map<const void*, EditorResizeHandlerSet>&
editor_resize_handlers() {
    static std::unordered_map<const void*, EditorResizeHandlerSet> table;
    return table;
}

/// The runtime context each adapter publishes, keyed by processor address for
/// the same layout reason as the handlers above.
///
/// Readers never lock or allocate, so `Processor::runtime_context()` is safe on
/// the audio thread: a slot's context pointer is stored before its owner is
/// published with release, a published context is never modified, and a slot
/// is cleared only when its processor is destroyed (or a new one is
/// constructed at the same address), which no reader of that processor can
/// observe.
///
/// The first kRuntimeContextSlots contexts live in a hashed table. Deletion
/// leaves holes, so lookups scan the longest displacement any insert has used
/// rather than stopping at an empty slot. Beyond that, contexts go to
/// append-only overflow segments linked through atomic pointers: a segment is
/// published with release after its first slot is filled and is never freed,
/// so a reader walks the chain without locking. A lookup that reaches the
/// overflow costs one pass over every overflow slot, which only processes
/// holding more than kRuntimeContextSlots live processors in one image pay;
/// the segments they grew stay allocated until the process exits.
///
/// Writers are rare (one publish and one release per processor) and serialize
/// on runtime_context_write_mutex(). Neither allocation nor deletion happens
/// under that mutex.
///
/// These are inline variables, so two images that share them (a platform that
/// coalesces weak symbols across images) share one table. Both sizes are
/// therefore part of the table's layout: never change them.
struct RuntimeContextSlot {
    std::atomic<const void*> owner{nullptr};
    std::atomic<const RuntimeContext*> context{nullptr};
};
inline constexpr std::size_t kRuntimeContextSlots = 2048;
inline constexpr std::size_t kRuntimeContextSegmentSlots = 1024;
struct RuntimeContextSegment {
    RuntimeContextSlot slots[kRuntimeContextSegmentSlots];
    std::atomic<RuntimeContextSegment*> next{nullptr};
};
inline RuntimeContextSlot runtime_context_slots[kRuntimeContextSlots];
inline std::atomic<std::size_t> runtime_context_max_probe{0};
inline std::atomic<RuntimeContextSegment*> runtime_context_overflow_head{nullptr};

inline std::mutex& runtime_context_write_mutex() {
    static std::mutex m;
    return m;
}

/// What a processor reads when no adapter published a context.
inline const RuntimeContext default_runtime_context{};

/// Called instead of asserting when something tries to replace a published
/// context; the first context always stays. Null (the default) asserts in
/// debug builds and ignores the write in release builds. Tests install a
/// handler to observe the refusal without aborting.
using RuntimeContextRewriteHandler = void (*)(const void* processor);
inline std::atomic<RuntimeContextRewriteHandler> runtime_context_rewrite_handler{nullptr};

inline std::size_t runtime_context_home(const void* owner) noexcept {
    auto v = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(owner));
    v ^= v >> 33;
    v *= 0xff51afd7ed558ccdULL;
    v ^= v >> 33;
    return static_cast<std::size_t>(v) & (kRuntimeContextSlots - 1);
}

/// The slot holding @p owner, or null. Lock-free; any thread.
inline RuntimeContextSlot* find_runtime_context_slot(const void* owner) noexcept {
    const auto home = runtime_context_home(owner);
    const auto probe = runtime_context_max_probe.load(std::memory_order_acquire);
    for (std::size_t i = 0; i <= probe && i < kRuntimeContextSlots; ++i) {
        auto& slot = runtime_context_slots[(home + i) & (kRuntimeContextSlots - 1)];
        if (slot.owner.load(std::memory_order_acquire) == owner)
            return &slot;
    }
    for (auto* segment = runtime_context_overflow_head.load(std::memory_order_acquire); segment;
         segment = segment->next.load(std::memory_order_acquire)) {
        for (auto& slot : segment->slots) {
            if (slot.owner.load(std::memory_order_acquire) == owner)
                return &slot;
        }
    }
    return nullptr;
}

inline const RuntimeContext* find_runtime_context(const void* owner) noexcept {
    if (auto* slot = find_runtime_context_slot(owner))
        return slot->context.load(std::memory_order_acquire);
    return nullptr;
}

/// How many contexts are published right now. Tests only.
inline std::size_t runtime_context_published_count_for_test() {
    std::lock_guard<std::mutex> lock(runtime_context_write_mutex());
    std::size_t count = 0;
    for (auto& slot : runtime_context_slots)
        count += slot.owner.load(std::memory_order_relaxed) != nullptr;
    for (auto* segment = runtime_context_overflow_head.load(std::memory_order_acquire); segment;
         segment = segment->next.load(std::memory_order_acquire)) {
        for (auto& slot : segment->slots)
            count += slot.owner.load(std::memory_order_relaxed) != nullptr;
    }
    return count;
}

inline void report_runtime_context_rewrite(const void* owner) {
    if (auto handler = runtime_context_rewrite_handler.load(std::memory_order_acquire)) {
        handler(owner);
        return;
    }
    assert(false && "a processor's RuntimeContext is set once and never rewritten");
}

inline void fill_runtime_context_slot(RuntimeContextSlot& slot, const void* owner,
                                      const RuntimeContext* context) noexcept {
    slot.context.store(context, std::memory_order_relaxed);
    slot.owner.store(owner, std::memory_order_release);
}

/// Publish @p context for @p owner. Returns false, keeping the first context,
/// when @p owner already has one.
inline bool publish_runtime_context(const void* owner, RuntimeContext context) {
    // Allocate before taking the lock; on refusal the copy is freed after it.
    auto published = std::make_unique<const RuntimeContext>(std::move(context));
    std::unique_ptr<RuntimeContextSegment> spare;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(runtime_context_write_mutex());
            if (find_runtime_context_slot(owner) != nullptr)
                break;

            const auto home = runtime_context_home(owner);
            for (std::size_t i = 0; i < kRuntimeContextSlots; ++i) {
                auto& slot = runtime_context_slots[(home + i) & (kRuntimeContextSlots - 1)];
                if (slot.owner.load(std::memory_order_relaxed) != nullptr)
                    continue;
                if (i > runtime_context_max_probe.load(std::memory_order_relaxed))
                    runtime_context_max_probe.store(i, std::memory_order_release);
                fill_runtime_context_slot(slot, owner, published.release());
                return true;
            }

            std::atomic<RuntimeContextSegment*>* tail = &runtime_context_overflow_head;
            for (auto* segment = tail->load(std::memory_order_acquire); segment;
                 segment = tail->load(std::memory_order_acquire)) {
                for (auto& slot : segment->slots) {
                    if (slot.owner.load(std::memory_order_relaxed) != nullptr)
                        continue;
                    fill_runtime_context_slot(slot, owner, published.release());
                    return true;
                }
                tail = &segment->next;
            }

            if (spare) {
                // Fill the first slot before the segment becomes reachable.
                fill_runtime_context_slot(spare->slots[0], owner, published.release());
                tail->store(spare.release(), std::memory_order_release);
                return true;
            }
        }
        // Every slot is taken: grow outside the lock, then look again (another
        // writer may have freed a slot or appended a segment meanwhile).
        spare = std::make_unique<RuntimeContextSegment>();
    }
    report_runtime_context_rewrite(owner);
    return false;
}

/// Drop @p owner's context. Called when a processor is destroyed and when a
/// new one is constructed at a reused address. The context is freed after the
/// lock is released.
inline void release_runtime_context(const void* owner) noexcept {
    std::unique_ptr<const RuntimeContext> doomed;
    {
        std::lock_guard<std::mutex> lock(runtime_context_write_mutex());
        if (auto* slot = find_runtime_context_slot(owner)) {
            slot->owner.store(nullptr, std::memory_order_release);
            doomed.reset(slot->context.exchange(nullptr, std::memory_order_acq_rel));
        }
    }
}

/// Panic request/state per processor, in a side table for the same layout
/// reason as the handlers above. The shared_ptr is handed to the adapter once,
/// off the audio thread; the audio thread never touches this table or its
/// mutex. Guarded by editor_resize_mutex().
inline std::unordered_map<const void*, std::shared_ptr<PanicState>>& panic_states() {
    static std::unordered_map<const void*, std::shared_ptr<PanicState>> table;
    return table;
}

/// The MIDI Learn engine a processor registered, in a side table for the same
/// layout reason as the handlers above. Read off the audio thread (an adapter's
/// host-learn callback); guarded by editor_resize_mutex().
inline std::unordered_map<const void*, state::MidiLearnEngine*>& midi_learn_engines() {
    static std::unordered_map<const void*, state::MidiLearnEngine*> table;
    return table;
}

}  // namespace detail

class EditorFactory;

/// The plugin processor interface.
///
/// This is the central abstraction in Pulp. Plugin developers subclass
/// Processor and implement four methods:
///
/// - descriptor() — returns plugin metadata
/// - define_parameters() — registers parameters with the state store
/// - prepare() — allocates resources at the given sample rate
/// - process() — real-time audio callback
///
/// Format adapters (VST3, AU, CLAP) wrap a Processor instance and
/// translate between the host API and Pulp's interface. The developer
/// writes one processor; the build system creates multiple format targets.
///
/// @code
/// class MyGain : public pulp::format::Processor {
///     PluginDescriptor descriptor() const override { ... }
///     void define_parameters(state::StateStore& store) override { ... }
///     void prepare(const PrepareContext& ctx) override { ... }
///     void process(BufferView<float>& out, const BufferView<const float>& in,
///                  MidiBuffer& midi_in, MidiBuffer& midi_out,
///                  const ProcessContext& ctx) override { ... }
/// };
/// @endcode
///
/// ## Thread Safety
///
/// - process() is called on the **audio thread**. No allocation, no locks,
///   no exceptions, no I/O.
/// - prepare() and release() are called on the **host thread** with the
///   audio thread stopped.
/// - define_parameters() is called once during construction on the host thread.
namespace detail {
/// The parameter-event queues adapters hand to opted-out processors, keyed by
/// address, with a flag param_events() sets when one of them is read. Static
/// storage and atomics only: param_events() runs on the audio thread, so the
/// lookup must not allocate, lock, or touch thread-local storage (a module's
/// thread-local block is allocated on a thread's first access).
struct ParamEventsOptOutSlot {
    std::atomic<const void*> queue{nullptr};
    std::atomic<bool> read{false};
};
inline constexpr std::size_t kParamEventsOptOutSlots = 256;
inline constexpr std::size_t kParamEventsOptOutProbe = 8;
inline ParamEventsOptOutSlot param_events_opt_out_slots[kParamEventsOptOutSlots];
inline std::atomic<std::size_t> param_events_opt_out_count{0};

inline std::size_t param_events_opt_out_home(const void* queue) noexcept {
    auto v = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(queue));
    v ^= v >> 33;
    v *= 0xff51afd7ed558ccdULL;
    v ^= v >> 33;
    return static_cast<std::size_t>(v) & (kParamEventsOptOutSlots - 1);
}

/// The slot registered for `queue`, or null.
inline ParamEventsOptOutSlot* param_events_opt_out_find(const void* queue) noexcept {
    const auto home = param_events_opt_out_home(queue);
    for (std::size_t i = 0; i < kParamEventsOptOutProbe; ++i) {
        auto& slot = param_events_opt_out_slots[(home + i) & (kParamEventsOptOutSlots - 1)];
        if (slot.queue.load(std::memory_order_acquire) == queue)
            return &slot;
    }
    return nullptr;
}
} // namespace detail

namespace detail {
/// Drop the track information kept for the processor at `owner`
/// (host_track_info.cpp).
void release_host_track_info(const void* owner);
} // namespace detail

class Processor {
public:
    Processor() {
        // Adapters clear the handler on editor close. If abnormal teardown
        // skips that close, make address reuse safe before this new instance
        // can observe a stale handler left under the same `this` key. Keep the
        // virtual destructor's declaration exactly as it is (declared here,
        // defined out of line in format.cpp): its spelling/order is part of
        // the frozen Processor node ABI.
        std::lock_guard<std::mutex> lock(detail::editor_resize_mutex());
        detail::editor_resize_handlers().erase(this);
        detail::panic_states().erase(this);
        detail::midi_learn_engines().erase(this);
        detail::release_runtime_context(this);
    }
    virtual ~Processor();

    /// Where this processor runs: wrapper format, embedding and host. The
    /// format adapter (or StandaloneApp, or an offline renderer) publishes it
    /// once, before the first callback, so it is already correct in
    /// `define_parameters()`, `prepare()`, `process()` and `create_view()`.
    /// It never changes afterwards, so the returned reference stays valid and
    /// its fields (strings included) may be read from any thread, the audio
    /// thread included; the lookup itself does not lock or allocate. A
    /// processor nothing published a context for reads a default context
    /// (`WrapperFormat::none`, `Embedding::plugin`, unknown host).
    const RuntimeContext& runtime_context() const noexcept {
        if (const auto* context = detail::find_runtime_context(this))
            return *context;
        return detail::default_runtime_context;
    }

    /// Whether an adapter has published this processor's runtime context.
    bool has_runtime_context() const noexcept {
        return detail::find_runtime_context(this) != nullptr;
    }

    /// @internal Called by the format adapter that owns this processor, once,
    /// right after creating it and before any other call into it. A second
    /// call keeps the first context, returns false, and asserts in debug
    /// builds. Host thread only.
    bool set_runtime_context(RuntimeContext context) {
        return detail::publish_runtime_context(this, std::move(context));
    }

    /// Whether this processor runs inside a plug-in host or the Pulp
    /// standalone app, derived from `runtime_context().embedding`: only
    /// `Embedding::standalone_app` reads as `standalone`. Lock-free; safe to
    /// call from `create_view()` and from any editor code. The same answer
    /// reaches scripted editors as `hostKind()`.
    EditorHostKind editor_host_kind() const noexcept {
        return runtime_context().embedding == Embedding::standalone_app ? EditorHostKind::standalone
                                                                        : EditorHostKind::plugin;
    }

    /// @internal Kept for callers that only know the editor host kind; new
    /// code publishes a full context with `set_runtime_context()`. Marking a
    /// processor `standalone` publishes a standalone-app context when none
    /// exists. Asking for a kind that contradicts a published context is a
    /// rewrite and is refused like one; asking for the kind it already has,
    /// or for `plugin` before any context exists, changes nothing.
    void set_editor_host_kind(EditorHostKind kind) {
        if (editor_host_kind() == kind)
            return;
        if (has_runtime_context()) {
            detail::report_runtime_context_rewrite(this);
            return;
        }
        RuntimeContext context;
        context.format = WrapperFormat::standalone;
        context.embedding = Embedding::standalone_app;
        context.host.type = HostType::Standalone;
        set_runtime_context(std::move(context));
    }

    /// Return the plugin's metadata. Called once during initialization.
    virtual PluginDescriptor descriptor() const = 0;

    /// Register parameters with the state store.
    /// Called once during construction. Add all automatable parameters here.
    virtual void define_parameters(state::StateStore& store) = 0;

    /// Prepare for processing. Allocate buffers, initialize filters.
    /// Called on the host thread with the audio thread stopped.
    virtual void prepare(const PrepareContext& context) = 0;

    /// Release resources. Called on the host thread with audio stopped.
    /// Processors that own active voices or other note-lifecycle state must
    /// clear it here; format adapters separately reset their inbound MPE
    /// trackers immediately after this call. For an in-place host reset, clear
    /// the same state when `ProcessContext::reset_requested` is true. A transport
    /// jump alone does not clear adapter tracker identities and therefore must
    /// not clear voice ownership.
    virtual void release() {}

    /// Pause processing for a heavy main-thread operation (preset load,
    /// convolution kernel reallocation, sample-rate change) that would
    /// otherwise need to either block in @c process() — fatal — or run
    /// in lock-step with @c process(), which is hard to get right. The
    /// host calls @c suspend() before the heavy op and @c resume()
    /// after; while suspended, @c process() is expected to output
    /// silence and skip the heavy state.
    ///
    /// Default no-op so the contract is opt-in: plug-ins that don't
    /// need it pay nothing. Plug-ins that override @c suspend() should
    /// flush their voices / set an internal "suspended" flag, and
    /// override @c resume() to clear it; @c process() then early-
    /// returns or zero-fills while the flag is set.
    ///
    /// Threading: both hooks run on the host / main thread, never
    /// from @c process(). Format adapters do not currently call these
    /// hooks automatically. Adapter integration stays additive once the
    /// canonical "suspend-then-load-preset" surface for each format is
    /// settled. Today the hooks exist so a plug-in can wire its own
    /// UI-thread "loading..." workflow against them.
    ///
    /// Standard suspend/resume guard: while suspended a processor should stop
    /// touching shared real-time state so a host can safely reconfigure it.
    virtual void suspend() {}

    /// Resume processing after a prior @c suspend(). Default no-op;
    /// the symmetric counterpart of @c suspend() above.
    virtual void resume() {}

    /// Serialize plugin-owned state that is not part of StateStore.
    ///
    /// Use this for opaque state that must survive host/session recall but
    /// should not be exposed as flat automatable parameters. The returned
    /// bytes travel alongside StateStore through the format adapters'
    /// save/load paths.
    ///
    /// Called on a host/main thread, never from process().
    virtual std::vector<uint8_t> serialize_plugin_state() const { return {}; }

    /// Publish an immutable custom-state snapshot from a non-audio thread.
    /// Once a snapshot has been published, host save callbacks copy it instead
    /// of invoking serialize_plugin_state(). This keeps large sampler,
    /// wavetable, and analysis payload serialization out of host-controlled
    /// save timing while preserving serialize_plugin_state() as a compatibility
    /// fallback for plugins that have not opted in.
    void publish_plugin_state_snapshot(std::vector<uint8_t> bytes) {
        auto snapshot = std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
        std::atomic_store_explicit(&published_plugin_state_, std::move(snapshot),
                                   std::memory_order_release);
    }

    void publish_plugin_state_snapshot(std::span<const uint8_t> bytes) {
        publish_plugin_state_snapshot(std::vector<uint8_t>(bytes.begin(), bytes.end()));
    }

    /// Returns null until the plugin opts into published snapshots. A non-null
    /// empty vector is meaningful: the plugin explicitly published no custom
    /// payload and serialize_plugin_state() must not be called.
    std::shared_ptr<const std::vector<uint8_t>> published_plugin_state_snapshot() const {
        return std::atomic_load_explicit(&published_plugin_state_,
                                         std::memory_order_acquire);
    }

    /// Restore plugin-owned state previously returned by
    /// serialize_plugin_state().
    ///
    /// An empty span means the host blob carried no plugin-owned payload
    /// (legacy state or a processor that saved only StateStore data). Plugins
    /// that override this hook should treat empty input as "reset persisted
    /// plugin-owned state to defaults". Return false to reject malformed or
    /// incompatible payloads.
    ///
    /// Called on a host/main thread with the audio thread stopped.
    virtual bool deserialize_plugin_state(std::span<const uint8_t>) { return true; }

    /// Memory-pressure levels a host can surface to a plugin. Mirrors the
    /// broad shape of iOS didReceiveMemoryWarning + Windows low-memory
    /// notifications + Android TrimMemory.
    enum class MemoryPressure {
        /// Hint only — trim obviously disposable caches, keep working set.
        Advisory,
        /// Serious — drop every cache the plugin can rebuild on demand
        /// (image atlases, analysis buffers, undo history beyond the last
        /// N entries). Audio rendering must continue.
        Critical,
    };

    /// Called on the main/UI thread when the host observes memory
    /// pressure. Default is a no-op — plugins that cache decoded images,
    /// analysis buffers, or paged samples override this to drop caches.
    /// Implementations MUST NOT block the audio thread; use the existing
    /// host-thread rules guidance in docs/reference/host-thread-rules.md
    /// for cache invalidation.
    ///
    /// Wiring:
    ///   iOS       — the platform layer receives didReceiveMemoryWarning;
    ///               routing that signal into processors is host-owned.
    ///   macOS     — the platform layer observes DISPATCH_MEMORYPRESSURE;
    ///               routing that signal into processors is host-owned.
    ///   Android   — the platform layer receives ComponentCallbacks2.onTrimMemory;
    ///               routing that signal into processors is host-owned.
    ///   Windows   — the platform layer samples GlobalMemoryStatusEx(); routing
    ///               that signal into processors is host-owned.
    virtual void on_memory_pressure(MemoryPressure /*level*/) {}

    /// Latency in samples introduced by this processor (default 0).
    /// Override for plugins that buffer or lookahead (e.g., compressors,
    /// linear-phase EQs). Hosts use this for delay compensation.
    virtual int latency_samples() const { return 0; }

    /// ── Opt-in DSP-state carry across a hot-reload (reload lane, item 1.6) ──
    /// On a hot-reload the new processor binds to the live StateStore (params +
    /// values preserved), but its DSP-internal state — delay lines, filter
    /// history, reverb tails, oscillator phase — starts COLD. Override this pair
    /// to carry that state so a delay's repeats or an LFO's phase survive the
    /// swap seamlessly instead of resetting (the crossfade masks a cold start,
    /// but the tail itself is otherwise lost).
    ///
    /// Contract:
    ///   * `serialize_dsp_state()` returns an opaque blob of the OLD processor's
    ///     DSP state (empty = "nothing to carry"; the default).
    ///   * `restore_dsp_state(blob)` loads it into the NEW processor and returns
    ///     true on success, false if the blob is unrecognized/incompatible.
    ///   * The format is the PLUGIN's own private concern. It is only ever read
    ///     back by the same plugin source across a hot-reload — the reload lane's
    ///     build-fingerprint + parameter-contract gates guarantee the two sides
    ///     are the same build, so a naive layout is safe (no versioning needed
    ///     for the hot-reload case; version it if you also persist it elsewhere).
    ///   * COLD-START FALLBACK IS ALWAYS SAFE: an empty blob or a `false` return
    ///     just leaves the new processor freshly prepared — it must NEVER fail
    ///     the swap. Called by ProcessorHotSwapSlot::swap() under its writer lock
    ///     (no audio reader is inside the old processor), so both calls run
    ///     off the audio thread; keep the blob bounded (it is copied while the
    ///     lock is held, which briefly stalls the audio thread into passthrough).
    ///
    /// NOTE: the two virtuals are DECLARED at the end of this class (after
    /// process(ProcessBuffers&)) — not here — to keep the Processor vtable
    /// additive-only (node_abi_gate): new virtuals must be appended after every
    /// pre-existing one. See the appended block below.

    /// Proposed bus layout passed to is_bus_layout_supported().
    ///
    /// Each entry's index matches the descriptor's input_buses /
    /// output_buses index, and each value is the number of channels the
    /// host is proposing for that bus. Sidechain buses appear at index 1
    /// (input side) when the descriptor declared one. Empty per-side
    /// vectors mean "the host did not propose buses on that side"
    /// (rare; treat as 'no opinion').
    ///
    /// Format adapters call this on the host thread before applying the
    /// layout. Returning false rejects the proposal and the adapter is
    /// expected to refuse the host's `setBusArrangements` / equivalent call.
    struct BusesLayout {
        std::vector<int> inputs;
        std::vector<int> outputs;
    };

    /// Validate a proposed bus layout. Default acceptance policy:
    ///
    ///   * Per-side bus count matches the descriptor.
    ///   * Each proposed channel count is mono or stereo; empty is accepted
    ///     only for a descriptor-declared zero-width or optional bus.
    ///
    /// Override for plugins that need a tighter contract (e.g. an
    /// instrument that only renders stereo out, a sidechain compressor
    /// that requires sidechain channels == main channels, surround
    /// processors that accept >2 channels). The format adapter MUST
    /// call this on the host thread — never from process().
    ///
    /// Adapters fall back to the descriptor's declared bus count + the
    /// empty/mono/stereo policy when a plugin doesn't override this hook,
    /// which preserves the prior default-acceptance behavior exactly.
    virtual bool is_bus_layout_supported(const BusesLayout& layout) const {
        const auto desc = descriptor();
        if (!desc.supported_bus_layouts.empty()) {
            return std::any_of(desc.supported_bus_layouts.begin(),
                               desc.supported_bus_layouts.end(),
                               [&](const auto& declared) {
                                   return declared.inputs == layout.inputs &&
                                          declared.outputs == layout.outputs;
                               });
        }
        if (!layout.inputs.empty() &&
            layout.inputs.size() != desc.input_buses.size())
            return false;
        if (!layout.outputs.empty() &&
            layout.outputs.size() != desc.output_buses.size())
            return false;
        auto side_ok = [](const auto& proposed, const auto& declared) {
            for (std::size_t i = 0; i < proposed.size(); ++i) {
                const int channels = proposed[i];
                if (channels == 1 || channels == 2) continue;
                if (channels == 0 &&
                    (declared[i].default_channels == 0 || declared[i].optional))
                    continue;
                return false;
            }
            return true;
        };
        if (!layout.inputs.empty() && !side_ok(layout.inputs, desc.input_buses))
            return false;
        if (!layout.outputs.empty() && !side_ok(layout.outputs, desc.output_buses))
            return false;
        return true;
    }

    /// Cross-adapter latency / tail change notifications.
    ///
    /// Called from `process()` on the audio thread when a plugin's
    /// latency or tail length changes mid-render (e.g. a linear-phase
    /// EQ flipping between FIR taps, a reverb extending its decay).
    /// The Processor sets an `std::atomic<bool>` pending-flag; the
    /// format adapter polls the flag on the host / main thread and
    /// republishes in whatever way that format sanctions. This is NOT
    /// the same call in each:
    ///
    ///   * VST3 — `restartComponent(kLatencyChanged)`, which per
    ///     `ivsteditcontroller.h` is itself a request that the host
    ///     "deactivate and reactivate the plug-in".
    ///   * AU v2 / v3 — `kAudioUnitProperty_Latency` PropertyChanged /
    ///     KVO on `latency`. Latency is an observable property there
    ///     with no restart precondition.
    ///   * CLAP — `clap_host->request_restart()` when the plugin is
    ///     ACTIVE, and `clap_host_latency->changed()` only from inside
    ///     the resulting `clap_activate()`. `clap/ext/latency.h` allows
    ///     the reported latency to move during activate and nowhere
    ///     else, so `changed()` alone on an active plugin announces a
    ///     value the host may not act on. An inactive CLAP plugin
    ///     reports directly.
    ///   * AAX — `SetSignalLatency`.
    ///
    /// **Audio-thread-safe.** Never call a host API from `process()`.
    ///
    void flag_latency_changed() noexcept {
        latency_changed_.store(true, std::memory_order_release);
    }
    void flag_tail_changed() noexcept {
        tail_changed_.store(true, std::memory_order_release);
    }

    /// Adapter-side polling helper. Returns true exactly once per
    /// `flag_*_changed()` call. The adapter calls this on the
    /// host / main thread; on `true` it must get the latest
    /// `latency_samples()` / `tail_samples` to the host by that
    /// format's sanctioned route (see `flag_latency_changed` above —
    /// for CLAP that is a restart request, not a direct push).
    // Polled by the adapters every block; a plain load keeps the common
    // nothing-changed case free of read-modify-write traffic.
    bool consume_latency_changed_flag() noexcept {
        return latency_changed_.load(std::memory_order_relaxed) &&
               latency_changed_.exchange(false, std::memory_order_acq_rel);
    }
    bool consume_tail_changed_flag() noexcept {
        return tail_changed_.load(std::memory_order_relaxed) &&
               tail_changed_.exchange(false, std::memory_order_acq_rel);
    }

    /// Non-mutating peek used by adapters that need to decide whether
    /// to ping the host for a main-thread callback without losing the
    /// pending edge (e.g. CLAP's `request_callback`). Does not clear
    /// the flag; the host-thread callback must still call
    /// `consume_*_changed_flag()` to drain it.
    bool latency_change_pending() const noexcept {
        return latency_changed_.load(std::memory_order_acquire);
    }
    bool tail_change_pending() const noexcept {
        return tail_changed_.load(std::memory_order_acquire);
    }

    /// Note-name change notification, same shape as the latency / tail pair
    /// above. A sampler that loads a new kit, or an instrument that switches
    /// articulation maps, raises this so the adapter republishes
    /// `note_names()` and the host relabels its piano roll.
    ///
    /// **Audio-thread-safe**, so a processor may raise it from `process()`.
    void flag_note_names_changed() noexcept {
        note_names_changed_.store(true, std::memory_order_release);
    }
    bool consume_note_names_changed_flag() noexcept {
        return note_names_changed_.exchange(false, std::memory_order_acq_rel);
    }
    bool note_names_change_pending() const noexcept {
        return note_names_changed_.load(std::memory_order_acquire);
    }

    /// Non-parameter state-change notification, same shape as the latency /
    /// tail / note-name flags above.
    ///
    /// Parameter edits already reach the host through the parameter system, so
    /// a host knows the project changed. State that lives *outside* that system
    /// leaves no such trace: a loaded sample or impulse response, an imported
    /// wavetable, an editor-only setting carried in the plugin's own state
    /// payload. Without a signal the host has no reason to believe anything
    /// changed, and a user can close the project and lose that work without
    /// ever being offered a save prompt. A Processor raises this whenever such
    /// state changes.
    ///
    /// The adapter republishes it on the main thread, with or without an
    /// editor open; several raises before delivery arrive as one.
    ///   * VST3: `IComponentHandler2::setDirty(true)`.
    ///   * CLAP: `clap_host_state::mark_dirty`, asked for through
    ///     `request_callback`.
    ///   * AU v2: property notices for `ClassInfo` and `PresentPreset`.
    ///   * AUv3: KVO on `fullState`, `fullStateForDocument`, `currentPreset`.
    ///     Apple documents no "state changed" notice for either AU, so whether
    ///     a given host then offers to save is up to that host.
    ///   * Standalone: saves its state file.
    ///   * AAX and LV2 do not consume the flag.
    /// The AU adapters wait about ten seconds for open parameter gestures to end.
    ///
    /// A host loading state neither clears this flag nor hides one raised
    /// meanwhile, so an edit made around a load is always reported. That
    /// includes a flag raised for the load itself: do not raise it for state
    /// `deserialize_plugin_state()` was just given, there or on a worker it
    /// starts, or opening a project marks it changed.
    ///
    /// Dropped without a notice: a flag raised while a CLAP or AU instance is
    /// being built, one still waiting when it closes, and one the host has no
    /// way to hear yet (docs/guides/formats.md lists these). Outside macOS,
    /// CLAP delivers only while the host calls `process()`. The standalone app
    /// clears the flag once, after restoring its own file at startup.
    ///
    /// **Audio-thread-safe**, so a processor may raise it from `process()`,
    /// though the usual caller is the editor or a file-load on the main thread.
    void flag_state_dirty() noexcept {
        state_dirty_.fetch_or(3, std::memory_order_release);
    }
    bool consume_state_dirty_flag() noexcept {
        return (state_dirty_.fetch_and(0xFE, std::memory_order_acq_rel) & 1u) != 0;
    }
    bool state_dirty_pending() const noexcept {
        return (state_dirty_.load(std::memory_order_acquire) & 1u) != 0;
    }
    void mark_state_dirty_seen() noexcept {
        state_dirty_.fetch_and(0xFD, std::memory_order_acq_rel);
    }
    bool state_dirty_since_mark() const noexcept {
        return (state_dirty_.load(std::memory_order_acquire) & 2u) != 0;
    }

    /// Process one buffer of audio. Called on the real-time audio thread.
    ///
    /// @param audio_output  Output buffer to fill (main bus)
    /// @param audio_input   Input buffer to read (main bus)
    /// @param midi_in       Incoming MIDI events (sample-accurate)
    /// @param midi_out      Outgoing MIDI events (for MIDI effects)
    /// @param context       Transport state and timing
    ///
    /// For sidechain input, call sidechain_input() which returns nullptr
    /// if no sidechain is connected.
    ///
    /// The input is read-only. A host or graph may hand the same input memory
    /// to several processors, or the host's own buffer, so writing through it
    /// (with a const_cast, or by passing it to an API that writes in place) is
    /// undefined behavior. A processor that needs to, such as a native core
    /// handing its buffers to a C interface as mutable, sets
    /// PluginDescriptor::node_capabilities.writes_input_buffers, and a graph
    /// then gives it private copies.
    virtual void process(
        audio::BufferView<float>& audio_output,
        const audio::BufferView<const float>& audio_input,
        midi::MidiBuffer& midi_in,
        midi::MidiBuffer& midi_out,
        const ProcessContext& context) = 0;

    /// Editor support. By default, all processors have an auto-generated editor
    /// built from their parameter definitions (using AutoUi). Override these to
    /// customize or disable the editor.

    /// Whether this processor has a GUI editor. Default true (AutoUi).
    virtual bool has_editor() const { return true; }

    /// What a scripted editor evaluates every time it opens and that does not
    /// depend on the instance: the text of the scripts it loads through
    /// `WidgetBridge::load_script()` (its ScriptedUiSession's script file, a
    /// design or help script loaded after the mount) and the inputs it passes
    /// to `__pulpRuntimeImport__(text, 'materialized-browser')`, byte-identical.
    ///
    /// When a host instantiates the plug-in, the format adapter hands this to
    /// a background worker that compiles the scripts and verifies the
    /// documents into the process-wide caches (see `editor_prewarm.hpp`), so
    /// the first editor open does not do that work inside the host's
    /// view-creation call. Asked at most once per plug-in bundle per process,
    /// on the host's instantiation thread, and never under a headless/CI
    /// environment, so keep it cheap: return views of embedded, static data.
    /// The views must stay valid for the life of the plug-in image.
    /// Default (`editor_prewarm()`, declared after `editor_background()`):
    /// nothing to prewarm.
    struct EditorPrewarm {
        std::vector<std::string_view> scripts;
        std::vector<std::string_view> materialized_documents;
        bool empty() const noexcept { return scripts.empty() && materialized_documents.empty(); }
    };

    /// Preferred editor window size in logical pixels.
    virtual std::pair<uint32_t, uint32_t> editor_size() const { return {400, 300}; }

    /// Return the full view size hints (preferred/min/max).
    ///
    /// Resolution order (first non-zero wins):
    /// 1. `PULP_PLUGIN_DESIGN_W` / `_H` compile-defs injected by
    ///    `pulp_add_plugin(... DESIGN_WIDTH N DESIGN_HEIGHT N)`. When set,
    ///    min is derived as preferred * 2/3, max as preferred * 2, and
    ///    aspect_ratio as W/H — so CLAP's `gui_can_resize` (which requires
    ///    min > 0) works without per-plugin overrides. Explicit
    ///    `DESIGN_MIN_*` / `DESIGN_MAX_*` args override the derived values.
    /// 2. `editor_size()` with no min/max bounds (legacy default).
    ///
    /// Override this method when a plugin needs runtime-computed bounds
    /// (e.g., a dynamically generated UI). Most imported-design plugins
    /// should use the CMake args instead — see `import-design` skill.
    virtual ViewSize view_size() const {
#ifdef PULP_PLUGIN_DESIGN_W
        return view_size_from_design(
            PULP_PLUGIN_DESIGN_W, PULP_PLUGIN_DESIGN_H,
            PULP_PLUGIN_DESIGN_MIN_W, PULP_PLUGIN_DESIGN_MIN_H,
            PULP_PLUGIN_DESIGN_MAX_W, PULP_PLUGIN_DESIGN_MAX_H);
#else
        auto [w, h] = editor_size();
        return ViewSize{w, h, 0, 0, 0, 0};
#endif
    }

    /// Create a custom view for this processor. Default returns nullptr,
    /// which signals the framework to build the default editor (scripted UI
    /// if configured, otherwise AutoUi from registered parameters).
    ///
    /// Override to return a fully custom `view::View` tree. The returned
    /// view is owned by the `ViewBridge` and destroyed when the editor
    /// closes. This method may be called multiple times during the lifetime
    /// of the processor (one per attached editor window).
    ///
    virtual std::unique_ptr<view::View> PULP_FORMAT_LEGACY_VIEW_NAME(create_view)();

    /// A custom settings tab this plugin contributes to the host's Settings UI.
    /// (The matching virtual `settings_sections()` is appended at the end of this class
    /// to preserve additive-only vtable ordering.)
    ///
    /// The view is owned through a type-erased deleter, so a SettingsSection can
    /// be constructed, moved and destroyed where view::View is incomplete: a
    /// consumer of pulp::format-core alone (the inline `settings_sections()`
    /// below destroys a vector of them) never needs the view layer. Only the
    /// constructor that adopts a view, and take_view(), live on the view side.
    ///
    /// Without Pulp's view layer (PULP_FORMAT_LEGACY_VIEW=0) there is no view
    /// to adopt: the type is private there and only fills the reserved slot.
#if !PULP_FORMAT_LEGACY_VIEW
  private:
#endif
    struct SettingsSection {
        using ViewDeleter = void (*)(view::View*);

        SettingsSection() noexcept : view(nullptr, &no_view) {}
        SettingsSection(std::string title, std::unique_ptr<view::View> view);
        ~SettingsSection() = default;
        SettingsSection(SettingsSection&&) noexcept = default;
        SettingsSection& operator=(SettingsSection&&) noexcept = default;
        SettingsSection(const SettingsSection&) = delete;
        SettingsSection& operator=(const SettingsSection&) = delete;

        /// Hand the view over as an ordinary owning pointer (empty if none).
        std::unique_ptr<view::View> take_view();

        std::string title;  ///< Tab label, e.g. "Models".
        /// Tab content (built by the plugin). Deleted by the deleter installed
        /// where it was adopted, so destroying it needs no view::View here.
        std::unique_ptr<view::View, ViewDeleter> view;

    private:
        static void no_view(view::View*) noexcept {}
    };
#if !PULP_FORMAT_LEGACY_VIEW
  public:
#endif

    /// Called after a view has been constructed and attached. Runs on the
    /// host/UI thread. Safe to read state and register UI listeners.
    virtual void PULP_FORMAT_LEGACY_VIEW_NAME(on_view_opened)(view::View& /*view*/) {}

    /// Called immediately before a view is destroyed. Runs on the UI thread.
    /// Use to unregister listeners; do not assume the view is still usable
    /// for drawing after this returns.
    virtual void PULP_FORMAT_LEGACY_VIEW_NAME(on_view_closed)(view::View& /*view*/) {}

    /// Called when the host resizes the editor window. Dimensions are in
    /// logical pixels. Runs on the UI thread.
    virtual void PULP_FORMAT_LEGACY_VIEW_NAME(on_view_resized)(view::View& /*view*/, uint32_t /*w*/,
                                                               uint32_t /*h*/) {}

    /// Editor-INITIATED host-window resize (the plugin↔host direction that
    /// `on_view_resized` does not cover). The editor calls this to ask the
    /// DAW/standalone host to resize the plugin window to (w × h) LOGICAL
    /// pixels AND to re-pin the design viewport + aspect ratio to the same
    /// size, so the content fills the new window with no letterbox / dark
    /// fill and no squish. Use it when the editor's own natural size changes
    /// at runtime — e.g. a chrome-hiding "player" mode that wants a smaller,
    /// differently-shaped window than its full authoring layout.
    ///
    /// The format adapter installs the actual host call (CLAP
    /// `clap_host_gui->request_resize`, VST3 `IPlugFrame::resizeView`, AU
    /// `preferredContentSize`, standalone `WindowHost::request_content_size`)
    /// via set_editor_resize_handler() when the editor opens, and clears it on
    /// close. Returns true when a handler is installed AND the host accepted
    /// the request; false when no editor is open, multiple editor windows make
    /// the target ambiguous, the host exposes no resize path, or the host
    /// refused (the editor should keep its current size).
    /// Main-thread / UI-thread only.
    ///
    /// The handlers live in a side table (detail::editor_resize_handlers),
    /// NOT a data member, so this capability adds nothing to `sizeof(Processor)`
    /// and stays ABI-compatible with prebuilt libraries.
    bool request_editor_resize(uint32_t width, uint32_t height) {
        std::vector<detail::EditorResizeHandlerEntry> candidates;
        {
            std::lock_guard<std::mutex> lock(detail::editor_resize_mutex());
            auto& table = detail::editor_resize_handlers();
            auto it = table.find(this);
            if (it == table.end()) return false;
            candidates.reserve(it->second.size());
            for (const auto& [owner, entry] : it->second) {
                (void)owner;
                candidates.push_back(entry);
            }
        }

        // Hosts may retain an editor object after detaching it from its
        // window. Such a stale-but-live registration must not make a reopened
        // editor look ambiguous. Evaluate attachment predicates outside the
        // side-table mutex: they are host callbacks and may re-enter teardown.
        // Two genuinely active views remain ambiguous and are refused.
        detail::EditorResizeHandler handler;
        for (const auto& candidate : candidates) {
            bool active = true;
            if (candidate.is_active) {
                // Format adapters own this predicate and must keep it
                // non-throwing: Processor is also compiled by exception-free
                // targets such as WebCLAP.
                active = candidate.is_active();
            }
            if (!active) continue;
            if (handler) return false;
            handler = candidate.handler;
        }
        return handler ? handler(width, height) : false;
    }

    /// Called when the host's transport state transitions between
    /// playing and stopped, or jumps to a new position. Default no-op.
    virtual void on_host_transport_changed(bool /*is_playing*/,
                                           double /*position_seconds*/) {}
    /// Called when the host's transport tempo changes. Default no-op.
    /// Override for plugins that care about tempo outside of a process()
    /// call — delay sync recomputation, tempo-synced LFO rate caches,
    /// UI BPM read-outs. Runs on the main/UI thread; the audio thread
    /// keeps reading the current tempo from ProcessContext as usual.
    virtual void on_host_tempo_changed(double /*new_tempo_bpm*/) {}

    /// Optional ARA 2.x document-controller factory.
    /// Plugins that opt in to ARA return a new AraDocumentController from
    /// this method; the format-adapter companion factory (VST3 / AU /
    /// CLAP) owns the instance and tears it down with the plugin.
    /// Default returns nullptr — the plugin is not ARA-aware.
    /// Forward-declared so plugin TUs that don't implement ARA don't
    /// need to pull `pulp/format/ara.hpp`.
    virtual std::unique_ptr<class AraDocumentController>
    create_ara_document_controller();

    /// Return the active scripted UI session when a custom create_view()
    /// path owns one. The default framework editor path is tracked by
    /// ViewBridge directly; processor-owned sessions use this hook so format
    /// adapters can still select scripted/GPU hosting and poll the session.
    virtual view::ScriptedUiSession* PULP_FORMAT_LEGACY_VIEW_NAME(active_scripted_ui)() {
        return nullptr;
    }
    virtual const view::ScriptedUiSession*
    PULP_FORMAT_LEGACY_VIEW_NAME(active_scripted_ui)() const {
        return nullptr;
    }

    /// Settings tabs this plugin contributes, composed by the host alongside its own
    /// host-owned tabs (e.g. Audio/MIDI device selection in the standalone). This keeps
    /// device selection a host concern — correct in a DAW, where the host owns the audio
    /// device — while letting a plugin surface its own settings (e.g. a model picker) in
    /// one unified Settings panel. Called when the settings UI is built; may be called
    /// again if it is rebuilt. (Appended last to preserve additive-only vtable ordering.)
#if !PULP_FORMAT_LEGACY_VIEW
  private:
#endif
    virtual std::vector<SettingsSection> PULP_FORMAT_LEGACY_VIEW_NAME(settings_sections)() {
        return {};
    }
#if !PULP_FORMAT_LEGACY_VIEW
  public:
#endif

    /// Estimate storage the next prepare() will allocate or reserve.
    ///
    /// Default is unknown/zero for source compatibility. Processors with large
    /// prepared resources should override this so hosts and tests can reject
    /// oversized configurations before allocation. Called on the host thread,
    /// never from process(). Appended to preserve additive-only vtable ordering.
    virtual PrepareResourceUsage estimate_prepare_resources(
        const PrepareContext&) const {
        return {};
    }

    /// Check the processor's estimate against the host-supplied prepare limits.
    ///
    /// Returning `None` means the estimate fits every non-zero limit. Hosts that
    /// want fail-closed prepare behavior can call this before `prepare()`.
    /// Appended to preserve additive-only vtable ordering.
    virtual PrepareResourceLimit check_prepare_resource_limits(
        const PrepareContext& context) const {
        return first_exceeded_prepare_resource_limit(
            estimate_prepare_resources(context), context.resource_limits);
    }

    /// Additive multi-bus process entry point.
    ///
    /// The default implementation preserves the existing plugin-author
    /// contract: it projects the active main output, optional main input, and
    /// optional sidechain input from `ProcessBuffers`, then calls the original
    /// main-in/main-out `process()` callback. Plugins that need direct access
    /// to auxes, multi-output instruments, or surround buses can override this
    /// method while older processors continue to work unchanged. Appended to
    /// preserve additive-only vtable ordering.
    virtual void process(
        ProcessBuffers& audio,
        midi::MidiBuffer& midi_in,
        midi::MidiBuffer& midi_out,
        const ProcessContext& context) {
        auto* output = audio.main_output();
        if (!output) return;

        audio::BufferView<const float> empty_input;
        auto* input = audio.main_input();
        auto* previous_sidechain = sidechain_;
        sidechain_ = audio.sidechain_input();
        process(*output, input ? *input : empty_input, midi_in, midi_out, context);
        sidechain_ = previous_sidechain;
    }

    /// Opt-in DSP-state carry across a hot-reload (reload lane, item 1.6).
    /// Documented in full next to `latency_samples()` above; DECLARED here (at the
    /// end of the vtable) so the Processor virtual order stays additive-only
    /// (node_abi_gate) after `is_bus_layout_supported`/`process` were frozen on
    /// main. serialize returns the OLD processor's opaque DSP-state blob (empty =
    /// nothing to carry); restore loads it into the NEW processor (false = cold
    /// start, always safe). Appended to preserve additive-only vtable ordering.
    virtual std::vector<std::byte> serialize_dsp_state() const { return {}; }
    virtual bool restore_dsp_state(const std::vector<std::byte>& /*blob*/) { return false; }

    /// Editor live-reload support (live-swap 1.9). A processor whose editor
    /// should rebuild IN PLACE while it is open — e.g. a `ReloadableShell` whose
    /// logic hot-swaps its `create_view()` — returns true here. The `ViewBridge`
    /// then hosts the editor under a STABLE root container so its content can be
    /// replaced live (the host keeps referencing the same root `View`) without
    /// the DAW re-instantiating the plugin. Default false: normal plugins are
    /// unaffected — no wrapper, no polling cost. Appended to preserve
    /// additive-only vtable ordering.
    virtual bool supports_editor_reload() const { return false; }

    /// Monotonic counter that increments each time this processor's editor
    /// content should be rebuilt (after a successful logic hot-swap). The editor
    /// idle tick polls this; when it changes, the `ViewBridge` rebuilds the
    /// primary view from `create_view()`. Only meaningful when
    /// `supports_editor_reload()` is true. Must be safe to call from the UI
    /// thread. Appended to preserve additive-only vtable ordering.
    virtual std::uint64_t editor_reload_generation() const { return 0; }

    /// Prepare scratch used by the default process_f64() fallback. Format
    /// adapters call this after the plugin's prepare() while audio is stopped, so
    /// a plugin that opts into f64 before overriding process_f64() can still run
    /// without allocating on the audio thread.
    void prepare_f64_fallback_scratch(const PrepareContext& context);
    void prepare_f64_fallback_scratch(const PrepareContext& context,
                                      const BusesLayout& layout);

    /// Native double-precision process entry point.
    ///
    /// Default implementation preserves compatibility for plugins that opt into
    /// f64 before porting their DSP: it converts the double main input to the
    /// prepared f32 fallback scratch, calls the original f32 process(), then
    /// converts the f32 main output back to double. The fallback never allocates
    /// during process(); if the adapter did not prepare enough scratch, it emits
    /// silence rather than growing buffers on the audio thread.
    virtual void process_f64(
        audio::BufferView<double>& audio_output,
        const audio::BufferView<const double>& audio_input,
        midi::MidiBuffer& midi_in,
        midi::MidiBuffer& midi_out,
        const ProcessContext& context);

    /// Additive double-precision richer-surface process entry point. The default
    /// routes simple main-bus blocks through process_f64() so processors that
    /// override the main-bus f64 virtual still run natively. For sidechain or aux
    /// blocks, it falls back through the f32 richer surface using prepared
    /// scratch so legacy sidechain/aux semantics are preserved without allocating
    /// on the audio thread.
    virtual void process_f64(
        ProcessBuffers64& audio,
        midi::MidiBuffer& midi_in,
        midi::MidiBuffer& midi_out,
        const ProcessContext& context);

    /// Non-realtime maintenance tick. Default: no-op.
    ///
    /// A processor whose control changes need work that process() must never do
    /// — decode, resample, FFT-plan, allocate — normally does it on its own
    /// background thread. Some hosts give it no thread to run on:
    ///
    ///   * WAM v2 in the browser. The entire module lives inside an
    ///     AudioWorklet; there is no second thread and no `std::thread`.
    ///   * WebCLAP in the browser, likewise (its `on_main_thread` callback is
    ///     the closest thing to a control thread).
    ///
    /// Those adapters call this hook from a NON-RENDER context after anything
    /// that could have dirtied the processor's derived state — a parameter
    /// write, a state restore, a re-prepare. A processor that has a real worker
    /// thread should do nothing here, or the worker and the host would race.
    ///
    /// WHO ACTUALLY CALLS IT (the contract is narrower than "any host"):
    ///
    ///   * WAM: the adapter marks the processor dirty on a control write and
    ///     calls this ONCE per block, right after the render call — so a burst
    ///     of control messages (a knob drag delivers many in one turn) collapses
    ///     into a single pass over the LATEST values. Do not rely on one tick
    ///     per parameter write; rely on "eventually, with the latest values".
    ///   * CLAP — including, but NOT limited to, WebCLAP: `clap_on_main_thread`
    ///     and `state.load` call it unconditionally. So a NATIVE CLAP plugin
    ///     gets this hook too (harmlessly: a processor with a worker returns
    ///     immediately). Do not assume "this only fires in a browser".
    ///   * VST3, AU, and the standalone host do NOT call it at all. A processor
    ///     that relies on it for correctness must ALSO have a worker (or do the
    ///     work in prepare()), or it will never reconcile in those formats.
    ///
    /// It is NOT an audio-thread callback and is never called from inside
    /// process(). In a worklet-only host it does run on the same OS thread as
    /// the render callback (just not inside it), so a long tick can still make
    /// the next quantum late — keep the work bounded, and prefer work that is
    /// proportional to what actually changed.
    ///
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).
    virtual void on_non_realtime_tick() {}

    /// RT-safe query: "I have non-realtime work waiting". Default false.
    ///
    /// Called from process() by adapters that can only reach the control thread
    /// by ASKING for it — CLAP (and therefore WebCLAP) delivers parameter
    /// changes as events inside process(), and the only way out is
    /// `clap_host->request_callback()` followed by `on_main_thread()`. The CLAP
    /// adapter peeks this flag each block, exactly as it already does for
    /// latency/tail changes, and requests the callback when it is set.
    ///
    /// MUST be realtime-safe: no locks, no allocation. Read atomics and compare.
    ///
    /// The WAM adapter also consults it once per block, so work a processor
    /// discovers for ITSELF (not just work a control write announced) still gets
    /// serviced there.
    ///
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).
    virtual bool non_realtime_tick_pending() const { return false; }

    /// Access the parameter state store.
    /// Use state().get_value(id) to read parameter values in process().
    ///
    /// The store belongs to the host, not to the Processor, and the Processor may
    /// reach it for its whole lifetime — including from its destructor, and from
    /// any worker thread that destructor is about to join. A host must therefore
    /// keep the store alive until the Processor is gone: declare the store *before*
    /// the `unique_ptr<Processor>`, since members are destroyed in reverse. Every
    /// host in this directory does; a host that gets it backwards hands a running
    /// thread a freed store, which crashes on plug-in close and nowhere else.
    state::StateStore& state() { return *state_store_; }
    const state::StateStore& state() const { return *state_store_; }

    /// Access sidechain input buffer (set by format adapters before process).
    /// Returns nullptr if no sidechain is connected or the bus is inactive.
    const audio::BufferView<const float>* sidechain_input() const { return sidechain_; }

    /// Access the per-note MPE expression buffer for this block. Returns
    /// nullptr unless the plugin declared MPE via PluginDescriptor legacy
    /// flags or node capabilities and the host/format adapter populated it.
    const midi::MpeBuffer* mpe_input() const { return mpe_input_; }

    /// Access the MIDI 2.0 UMP buffer for this block. Returns nullptr
    /// unless the plugin declared UMP via PluginDescriptor legacy flags or
    /// node capabilities and the host/format adapter populated it.
    const midi::UmpBuffer* ump_input() const { return ump_input_; }

    /// Access sample-accurate parameter automation for this block. Returns
    /// nullptr when the current host path did not provide a parameter-event
    /// queue; an empty queue means the adapter participated but the block had
    /// no parameter events.
    ///
    /// In VST3, AU v2 and CLAP the queue is always empty for a processor whose
    /// wants_sample_accurate_parameters() returns false. A read in that state
    /// is a mistake (the processor opted out of the points it is looking
    /// for), so it is recorded (one relaxed store, safe on the audio thread)
    /// in the adapter's ParamEventsOptOutMonitor, which logs it once, off the
    /// audio thread, naming the override.
    const state::ParameterEventQueue* param_events() const {
        if (param_events_ != nullptr &&
            detail::param_events_opt_out_count.load(std::memory_order_relaxed) != 0) {
            if (auto* slot = detail::param_events_opt_out_find(param_events_))
                slot->read.store(true, std::memory_order_relaxed);
        }
        return param_events_;
    }

    /// Timestamped host modulation events for the current block. CLAP
    /// PARAM_MOD events retain their sample offsets here; the StateStore
    /// modulation offset remains the compatibility snapshot for processors
    /// that only consume block-rate modulation.
    const state::ModulationEventQueue* modulation_events() const {
        return modulation_events_;
    }

    /// Emit a sample-accurate parameter change to the host from `process()`.
    ///
    /// Call this when the plugin itself changes a parameter mid-block (e.g. an
    /// LFO-driven macro, a modeled control) and you want the host to record the
    /// change at its exact sample offset rather than as a single coalesced
    /// value at block start. `value` is in the plain parameter domain;
    /// `sample_offset` is relative to the start of the current block. The host
    /// adapter drains these events after `process()` and clamps the offset to
    /// the block length. Returns false when no output queue is wired (the
    /// current format/host path does not carry sample-accurate output) or the
    /// per-block queue is full — in either case the adapter's end-of-block
    /// snapshot still reports the parameter's final value, so no change is lost.
    ///
    /// Realtime-safe: pushes into a fixed-capacity queue, never allocates or
    /// locks. Only valid to call from within `process()`.
    bool push_output_param_event(state::ParamID id, float value,
                                 std::uint32_t sample_offset) noexcept {
        if (output_param_events_ == nullptr) return false;
        return output_param_events_->push(state::ParameterEvent{
            id, static_cast<int32_t>(sample_offset), value, 0});
    }

    /// Access the output parameter-event queue, if the adapter wired one.
    const state::ParameterEventQueue* output_param_events() const {
        return output_param_events_;
    }

    /// @internal Framework sets these during initialization / processing.
    void set_state_store(state::StateStore* store) { state_store_ = store; }
    /// @internal
    void set_sidechain(const audio::BufferView<const float>* sc) { sidechain_ = sc; }
    /// @internal Called by format adapters before process() when MPE is on.
    void set_mpe_input(const midi::MpeBuffer* mpe) { mpe_input_ = mpe; }
    /// @internal Called by format adapters before process() when UMP is on.
    void set_ump_input(const midi::UmpBuffer* ump) { ump_input_ = ump; }
    /// @internal Called by format adapters before process().
    void set_param_events(const state::ParameterEventQueue* events) { param_events_ = events; }
    /// @internal Called by format adapters before process().
    void set_modulation_events(const state::ModulationEventQueue* events) {
        modulation_events_ = events;
    }
    /// @internal Called by format adapters before process() to receive
    /// sample-accurate output parameter events pushed via
    /// push_output_param_event(). The adapter owns the queue, clears it before
    /// each block, and drains it after process().
    void set_output_param_events(state::ParameterEventQueue* events) { output_param_events_ = events; }

    /// @internal Installed by the format adapter when the editor opens (and
    /// cleared with a null handler on close — MUST be cleared before the
    /// captured editor host / bridge is destroyed). The handler performs the
    /// host-specific window resize AND re-pins the design viewport / aspect to
    /// the requested (w, h). Stored in a side table keyed by `this` (see
    /// detail::editor_resize_handlers) so `Processor`'s layout is unchanged.
    void set_editor_resize_handler(
        std::function<bool(uint32_t, uint32_t)> handler) {
        set_editor_resize_handler(this, std::move(handler));
    }

    /// @internal Register a resize handler owned by one editor instance.
    /// Passing a null handler removes only that owner's entry, so closing one
    /// of several simultaneous views cannot disable another live view.
    void set_editor_resize_handler(
        const void* editor_owner,
        std::function<bool(uint32_t, uint32_t)> handler,
        std::function<bool()> is_active = {}) {
        if (!editor_owner) return;
        std::lock_guard<std::mutex> lock(detail::editor_resize_mutex());
        auto& table = detail::editor_resize_handlers();
        if (handler) {
            table[this][editor_owner] = {
                std::move(handler), std::move(is_active)};
        } else {
            auto it = table.find(this);
            if (it == table.end()) return;
            it->second.erase(editor_owner);
            if (it->second.empty()) table.erase(it);
        }
    }

    /// Names for individual notes, shown by hosts in the piano roll and drum
    /// editors. Default empty: the host labels notes with bare pitches, which
    /// is what every plug-in did before this hook existed.
    ///
    /// Override for instruments whose keys mean something other than pitch —
    /// a drum kit ("Kick", "Snare", "Closed Hat"), a sampler's keyswitch range
    /// ("Legato", "Staccato"), a step trigger grid. Entries may use the -1
    /// wildcard for port and channel to name a key across all of them.
    ///
    /// Called on the host / main thread, never from `process()`. Raise
    /// `flag_note_names_changed()` when the list changes so the adapter
    /// republishes it.
    ///
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).
    virtual std::vector<NoteName> note_names() const { return {}; }

    /// Named value channels this processor publishes for its UI — gain
    /// reduction, an envelope follower, a spectrum, or bounded trigger
    /// occurrences — i.e. UI data that is NOT a parameter. Returning `nullptr`
    /// (the default) means the processor declares none, and nothing in the
    /// framework runs on its behalf: the cost of not using this is structurally
    /// zero, not a per-block branch.
    ///
    /// Own the set as a subclass member and declare its channels in your
    /// constructor, before audio starts. The returned pointer must outlive
    /// every view attached to this processor.
    ///
    /// Threading: `publish()` on a channel is audio-thread safe. Reads happen
    /// on the FrameClock thread and nowhere else — the single-reader-thread
    /// contract is load-bearing, see value_source.hpp.
    ///
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).
    virtual view::ValueChannelSet* value_channels() { return nullptr; }

    /// Synchronously visit the current value-channel set while the processor
    /// keeps it alive. Callers that need to claim an attachment from a processor
    /// whose implementation can replace its backing instance must do so inside
    /// this callback rather than retaining the raw value_channels() result.
    ///
    /// The callback must stay bounded and must not re-enter this processor. The
    /// pointer is non-owning and is valid only for the callback unless the
    /// concrete processor independently guarantees a longer lifetime.
    ///
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).
    virtual void visit_value_channels(
        const std::function<void(view::ValueChannelSet*)>& visitor) {
        if (visitor) visitor(value_channels());
    }

    /// Synchronously visit the active scripted-UI session while the processor
    /// keeps it alive. Reloadable processors must retain their active-generation
    /// lease for the full callback instead of returning a reload-owned raw
    /// pointer to the caller.
    ///
    /// The pointer is non-owning and is valid only for the callback. The
    /// callback must stay bounded and must not re-enter this processor.
    ///
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).
    virtual void PULP_FORMAT_LEGACY_VIEW_NAME(visit_active_scripted_ui)(
        const std::function<void(view::ScriptedUiSession*)>& visitor) {
        if (visitor)
            visitor(PULP_FORMAT_LEGACY_VIEW_NAME(active_scripted_ui)());
    }

    /// Const counterpart to visit_active_scripted_ui().
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).
    virtual void PULP_FORMAT_LEGACY_VIEW_NAME(visit_active_scripted_ui)(
        const std::function<void(const view::ScriptedUiSession*)>& visitor) const {
        if (visitor)
            visitor(PULP_FORMAT_LEGACY_VIEW_NAME(active_scripted_ui)());
    }

    /// Opt in when a processor-owned scripted editor must reload its existing
    /// session rather than rebuilding through create_view(). Kept separate
    /// from active_scripted_ui() so existing custom scripted processors retain
    /// the ordinary create_view() reload path.
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).
    virtual bool supports_in_place_scripted_ui_reload() const { return false; }

    /// Reload a processor-owned scripted editor in place when the editor
    /// generation changes. An override owns its locking protocol and promises
    /// that the session returned at open remains authoritative, retains the
    /// hosted root, and carries the current generation's script path. Returning
    /// false leaves the generation pending. Only called when
    /// supports_in_place_scripted_ui_reload() returns true.
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).
    virtual bool reload_active_scripted_ui_in_place(std::string* /*error*/) {
        return false;
    }

    /// Process the additive block contract directly. In-process graph nodes use
    /// this only when the descriptor opts into dense audio-rate modulation.
    /// Appended to preserve every existing virtual slot.
    virtual bool process_block(ProcessBlock&) {
        return false;
    }

    /// The editor's own background colour, as 0xRRGGBB.
    ///
    /// A host-embedded editor returns its view before its document has drawn
    /// (view-first opening), so the host's first frames — and the native
    /// layer behind them — show nothing but this colour, as do the letterbox
    /// bars around a pinned design viewport. Return the colour the editor
    /// paints behind everything else (for a scripted UI, its page/root
    /// background) so the editor opens looking like itself instead of a
    /// framework default.
    ///
    /// Called on the main thread each time an editor opens, so it may depend on
    /// state (an editor with user-selectable colour schemes returns the active
    /// scheme's background). `std::nullopt` uses the editor root's theme
    /// `bg.primary`, which is what a native or AutoUi editor paints. See
    /// `ViewBridge::editor_background_rgb()`.
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).
    virtual std::optional<std::uint32_t> editor_background() const {
        return std::nullopt;
    }

    /// See `EditorPrewarm` above. Appended to preserve additive-only vtable
    /// ordering (node_abi_gate).
    virtual EditorPrewarm editor_prewarm() const { return {}; }

    /// Whether this processor reads sample-accurate parameter automation:
    /// `param_events()`, a `state::ParamCursor`, or `for_each_subblock()`.
    ///
    /// Default true: the VST3, AU v2 and CLAP adapters deliver every automation
    /// point in `param_events()` with its sample offset, and the store holds
    /// each parameter's end-of-block value during `process()`. AU v2 renders
    /// one call per scheduled slice unless
    /// `wants_au_scheduled_parameter_slices()` returns false.
    ///
    /// Return false from a processor that reads its parameters once per block
    /// (`state().get_value()`) and never looks at the queue. Those adapters
    /// then write each automated parameter's last value in the block to the
    /// store once, before `process()`, leave `param_events()` empty, and AU v2
    /// renders the whole buffer in one call, so dense host automation costs
    /// nothing per point. Asked once, when the adapter creates the processor.
    /// Other hosting paths (AU v3, LV2, AAX, the standalone and headless hosts,
    /// graph nodes) deliver every point either way. Appended to preserve
    /// additive-only vtable ordering (node_abi_gate).
    virtual bool wants_sample_accurate_parameters() const {
        return true;
    }

    /// AU v2 only, and only for a processor that wants sample-accurate
    /// parameters. Default true: one `process()` call per slice between
    /// scheduled events, with the store at each slice's starting value and
    /// the slice's points in `param_events()` relative to the slice. Return
    /// false from a processor that reads automation only through
    /// `param_events()` (or a `ParamCursor` over it) to render the buffer in
    /// one call, as VST3 and CLAP do: every point at its buffer offset and the
    /// store at its end-of-buffer value. Other formats ignore it. Appended to
    /// preserve additive-only vtable ordering (node_abi_gate).
    virtual bool wants_au_scheduled_parameter_slices() const {
        return true;
    }

    /// The UI-agnostic editor factory for this processor, or null.
    ///
    /// A non-null factory builds this processor's editors through the
    /// editor-host contract in `pulp/format/editor_host.hpp`: one
    /// `EditorFactory` creates an `Editor` per window and role, each bound to
    /// the processor through an `EditorContext`. The factory belongs to the
    /// processor and must outlive every editor it creates; the returned
    /// pointer is non-owning. Called on the host's main thread.
    ///
    /// The default returns the factory of the UI package this plug-in's
    /// binary declares with `pulp_add_plugin(... UI <package>)` (see
    /// `pulp/format/editor_package.hpp`), so a plug-in gets its package's
    /// editor without overriding this. Each plug-in binary carries its own
    /// choice; every processor in that binary that does not override this
    /// shares it. An override wins over the package.
    ///
    /// Null (no UI package, `UI none`, and no override) leaves the processor
    /// on the existing editor path (`has_editor()`, `create_view()` and the
    /// hooks around them), which format adapters keep using unchanged. A
    /// processor with no factory and `has_editor() == false` is headless.
    ///
    /// Defined out of line (format.cpp) so a derived class's vtable names
    /// this exported member rather than the hidden image-local accessor: a
    /// hot-reload logic dylib resolves Processor's members from the plug-in
    /// that loads it, and could not resolve a hidden symbol.
    ///
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).
    virtual EditorFactory* editor_factory();

    /// Panic hook: stop this plug-in's own voices. Called on the audio thread
    /// by a host adapter that services panic requests (see pulp/format/panic.hpp),
    /// before `process()`, when `request_panic()` was raised. `immediate` means
    /// hard-stop (release tails cut, the MIDI CC 120 semantic); `release` means
    /// enter the normal release (CC 123). A processor that owns a
    /// `midi::Synthesiser` implements it as `synth.panic(mode == PanicMode::immediate)`.
    /// Must be real-time safe. Default: no-op. Appended to preserve additive-only
    /// vtable ordering (node_abi_gate).
    virtual void on_panic(PanicMode /*mode*/) {}

    /// True when the AU class info already carries this processor's own bytes
    /// under a key the AU class itself writes and restores, so the adapter's
    /// copy of the state should hold the parameters only.
    ///
    /// Default false: the adapter's blob carries serialize_plugin_state() too.
    /// When true, save omits that payload, and restoring such a blob applies
    /// the parameters and does NOT call deserialize_plugin_state(); the owning
    /// AU class restores its own bytes. Blobs saved without the opt-in (or in
    /// the earlier `pulp-state` format) still restore their payload.
    virtual bool class_info_owns_plugin_state() const {
        return false;
    }

    /// True when serialize_plugin_state() / deserialize_plugin_state() already
    /// restore every parameter, so the CLAP and VST3 state may leave out the
    /// parameter store.
    ///
    /// Default false: those adapters write every parameter's id and value (about
    /// 8 bytes per parameter) beside the processor's bytes. When true and the
    /// processor produced a non-empty payload, they write a parameter-free store
    /// instead and take every value from deserialize_plugin_state(); a processor
    /// whose payload is empty keeps the full store. States saved before the
    /// opt-in, with the full store, still load: the store is applied first, then
    /// the processor's restore runs and wins. A state saved with the opt-in and
    /// loaded by a release that predates it restores the processor's bytes and
    /// leaves any parameter those bytes do not carry at its current value.
    /// AUv3, headless and standalone state are not affected.
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).
    virtual bool plugin_state_carries_parameters() const {
        return false;
    }
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).

    /// The host changed what it says about this plug-in's track: see
    /// `pulp/format/host_track_info.hpp`. Called on the thread the host
    /// delivers on (usually main or control; AU v2 and AAX hosts may use any
    /// non-audio thread), with the whole
    /// current value, only when it differs from the last one. It may arrive
    /// before `prepare()`, while an editor is open, repeatedly, or never. Do
    /// not share the value with `process()` through a lock. Appended to
    /// preserve additive-only vtable ordering (node_abi_gate).
    virtual void on_host_track_info_changed(const HostTrackInfo& /*info*/) {}

    /// The host's name for itself arrived or changed: see `host_name()`. Same
    /// threads and timing as `on_host_track_info_changed()`. Appended to
    /// preserve additive-only vtable ordering (node_abi_gate).
    virtual void on_host_name_changed(const std::string& /*name*/) {}

    /// @internal Called by format adapters, and by processors that wrap
    /// another, with a complete snapshot. Sanitizes the strings, stores it and
    /// notifies. Returns false when nothing changed. Never the audio thread.
    /// Virtual so the call lands in the module that built this processor: a
    /// hot-reloaded logic library can carry its own copy of Pulp, and that copy
    /// is the one its `host_track_info()` reads. Do not override. Appended to
    /// preserve additive-only vtable ordering (node_abi_gate).
    virtual bool set_host_track_info(HostTrackInfo info);

    /// @internal The same for `host_name()`; an empty name means unknown.
    /// Appended to preserve additive-only vtable ordering (node_abi_gate).
    virtual bool set_host_name(std::string_view name);

    /// Ask the plug-in to silence itself and, where the host has MIDI output,
    /// end the notes it has sent. Safe from any non-real-time thread (a UI
    /// button, a script, a menu): it records the request and returns at once;
    /// the next audio block services it. Does nothing audible if the host
    /// adapter does not service panic requests; check `panic_capabilities()`.
    /// The state lives in a side table, so this adds nothing to
    /// `sizeof(Processor)`.
    void request_panic(PanicMode mode = PanicMode::immediate) {
        panic_state()->request(mode);
    }

    /// What a panic request can do in the current host. Cheap; any thread.
    PanicCapabilities panic_capabilities() const {
        return panic_state()->capabilities();
    }

    /// Register the MIDI Learn engine this processor owns so a host adapter can
    /// reach it (VST3 `IMidiLearn` forwards the controller the host saw move).
    /// Pass nullptr to unregister. Prefer `format::MidiLearnHandle`
    /// (midi_learn_support.hpp), which does both. Main thread; the engine must
    /// outlive the registration.
    void set_midi_learn_engine(state::MidiLearnEngine* engine) {
        std::lock_guard<std::mutex> lock(detail::editor_resize_mutex());
        if (engine)
            detail::midi_learn_engines()[this] = engine;
        else
            detail::midi_learn_engines().erase(this);
    }

    /// The registered MIDI Learn engine, or nullptr. Not for the audio thread.
    state::MidiLearnEngine* midi_learn_engine() const {
        std::lock_guard<std::mutex> lock(detail::editor_resize_mutex());
        const auto& table = detail::midi_learn_engines();
        const auto it = table.find(this);
        return it == table.end() ? nullptr : it->second;
    }

    /// The request/state object adapters service. Created on first use, off the
    /// audio thread: fetch it once at prepare time and keep the pointer.
    std::shared_ptr<PanicState> panic_state() const {
        std::lock_guard<std::mutex> lock(detail::editor_resize_mutex());
        auto& slot = detail::panic_states()[this];
        if (!slot)
            slot = std::make_shared<PanicState>();
        return slot;
    }

    /// The latest track information from the host; all fields empty when it
    /// has sent none. Safe from any non-real-time thread; it locks and copies,
    /// so never call it from `process()`.
    HostTrackInfo host_track_info() const;

    /// Call `callback` on each later change, on the same thread as
    /// `on_host_track_info_changed()` and after it, until the returned
    /// subscription is destroyed. It does not replay the current value: read
    /// `host_track_info()` right after subscribing. An editor uses this instead of
    /// polling.
    HostTrackInfoSubscription
    subscribe_host_track_info(std::function<void(const HostTrackInfo&)> callback);

    /// What the hosting application calls itself, as sent: it may be a product
    /// name or a bundle identifier. Empty when the host has not said, or when
    /// the format does not report it (docs/guides/host-track-info.md). Unlike
    /// `runtime_context().host_reported_name` it never guesses from the
    /// process, and it can arrive after construction. Not for the audio thread.
    std::string host_name() const;

    /// Like `subscribe_host_track_info()`, for `host_name()`.
    HostNameSubscription subscribe_host_name(std::function<void(const std::string&)> callback);

  private:
    std::shared_ptr<const std::vector<uint8_t>> published_plugin_state_;
    static constexpr std::size_t kF64FallbackMaxBuses = 16;

    static bool requires_rich_f64_fallback(const ProcessBuffers64& audio);

    bool f64_fallback_capacity_ok(std::size_t input_channels,
                                  std::size_t output_channels,
                                  std::size_t frames) const;

    bool f64_fallback_process_buffers_capacity_ok(
        const ProcessBuffers64& audio) const;

    static void copy_f64_to_f32(audio::BufferView<float> dst,
                                const audio::BufferView<const double>& src);

    static void copy_f32_to_f64(audio::BufferView<double> dst,
                                const audio::BufferView<const float>& src);

    static void clear_active_outputs(ProcessBuffers64& audio);

    void process_f64_via_f32_process_buffers(ProcessBuffers64& audio,
                                             midi::MidiBuffer& midi_in,
                                             midi::MidiBuffer& midi_out,
                                             const ProcessContext& context);

    state::StateStore* state_store_ = nullptr;
    const audio::BufferView<const float>* sidechain_ = nullptr;
    const midi::MpeBuffer* mpe_input_ = nullptr;
    const midi::UmpBuffer* ump_input_ = nullptr;
    const state::ParameterEventQueue* param_events_ = nullptr;
    const state::ModulationEventQueue* modulation_events_ = nullptr;
    state::ParameterEventQueue* output_param_events_ = nullptr;
    audio::Buffer<float> f64_fallback_input_scratch_;
    audio::Buffer<float> f64_fallback_output_scratch_;
    std::array<audio::Buffer<float>, kF64FallbackMaxBuses> f64_fallback_input_bus_scratch_{};
    std::array<audio::Buffer<float>, kF64FallbackMaxBuses> f64_fallback_output_bus_scratch_{};
    std::array<ProcessBusBufferView<const float>, kF64FallbackMaxBuses> f64_fallback_input_views_{};
    std::array<ProcessBusBufferView<float>, kF64FallbackMaxBuses> f64_fallback_output_views_{};
    // RT-safe pending flags published from process() and consumed by adapters
    // on the host / main thread.
    std::atomic<bool> latency_changed_{false};
    std::atomic<bool> tail_changed_{false};
    std::atomic<bool> note_names_changed_{false};
    std::atomic<std::uint8_t> state_dirty_{0}; // bit 0: undelivered; bit 1: raised since the mark
};

/// Records, for one adapter, whether an opted-out processor read
/// param_events(), and logs it once. The state lives outside Processor so its
/// layout stays fixed: a plug-in built against an earlier header may have
/// placed its own first members in Processor's tail padding, so Processor
/// gains no data members.
///
/// The adapter arms it once, on the main thread, with the queue it hands the
/// processor; that registers the queue's address. param_events() looks the
/// address up and marks it, with atomics on static storage only. report() runs
/// off the audio thread when the host deactivates or releases the processor.
/// When every slot near the queue's home is taken, the read is not recorded.
///
/// The queue and its monitor are members of the same adapter object, so the
/// queue's storage is released only after the monitor's destructor has
/// cleared the slot: no other queue can take that address while the slot
/// still names it. A caller that owns the two separately must keep the queue
/// alive until the monitor is destroyed or re-armed.
class ParamEventsOptOutMonitor {
  public:
    ParamEventsOptOutMonitor() = default;
    ParamEventsOptOutMonitor(const ParamEventsOptOutMonitor&) = delete;
    ParamEventsOptOutMonitor& operator=(const ParamEventsOptOutMonitor&) = delete;
    ~ParamEventsOptOutMonitor() {
        disarm();
    }

    /// Registers `queue` when the processor opted out; does nothing otherwise.
    void arm(bool opted_out, const state::ParameterEventQueue* queue) noexcept {
        disarm();
        if (!opted_out || queue == nullptr)
            return;
        const auto home = detail::param_events_opt_out_home(queue);
        for (std::size_t i = 0; i < detail::kParamEventsOptOutProbe; ++i) {
            auto& slot = detail::param_events_opt_out_slots[(home + i) &
                                                            (detail::kParamEventsOptOutSlots - 1)];
            const void* expected = nullptr;
            // Only a slot this monitor claims is reset: a probed slot may
            // belong to another adapter whose record must survive.
            if (slot.queue.compare_exchange_strong(expected, queue, std::memory_order_acq_rel)) {
                slot.read.store(false, std::memory_order_relaxed);
                slot_ = &slot;
                detail::param_events_opt_out_count.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }

    /// True once the processor read param_events() while opted out.
    bool read_while_opted_out() const noexcept {
        return slot_ != nullptr && slot_->read.load(std::memory_order_relaxed);
    }

    /// Logs, once, that `processor` read param_events() while opted out.
    /// Main thread only. Returns true when it logged.
    bool report(const Processor& processor);

  private:
    void disarm() noexcept {
        if (slot_ == nullptr)
            return;
        slot_->queue.store(nullptr, std::memory_order_release);
        slot_->read.store(false, std::memory_order_relaxed);
        detail::param_events_opt_out_count.fetch_sub(1, std::memory_order_relaxed);
        slot_ = nullptr;
    }

    detail::ParamEventsOptOutSlot* slot_ = nullptr;
    bool reported_ = false;
};

/// Factory function type — plugins provide this to create processor instances.
using ProcessorFactory = std::unique_ptr<Processor>(*)();

} // namespace pulp::format
