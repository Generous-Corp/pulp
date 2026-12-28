// pulp-format: the Processor vtable anchor.
//
// The destructor is the first non-inline, non-pure virtual on Processor. Keep
// The default view factory is the first non-inline virtual, so its definition
// anchors the Processor vtable in pulp-format-core without compiling against
// the view include tree. Returning nullptr only needs the forward declaration
// from processor.hpp, and keeping the symbol in core is required by core-only
// consumers whose derived vtables retain the slot.
#include <pulp/format/editor_package.hpp>
#include <pulp/format/format.hpp>
#if PULP_FORMAT_LEGACY_VIEW
#include <pulp/view/view.hpp>
#endif

#include <atomic>
#include <thread>

namespace pulp::format {

#if !PULP_FORMAT_LEGACY_VIEW
} // namespace pulp::format

// See processor.hpp: the marker a macro-0 caller links against.
extern "C" const char pulp_format_core_was_built_with_PULP_FORMAT_LEGACY_VIEW_0 = 0;

namespace pulp::format {

// Completes the opaque stand-in for the reserved create_view() slot, which
// libstdc++ needs to instantiate ~unique_ptr<View> below. No one can construct
// one, so the reserved slot can only ever return null.
namespace view {
class View {
  public:
    View() = delete;
    virtual ~View() = default;
};
} // namespace view
#endif

namespace detail {

/// One host state load, with the thread running it, so flag_state_dirty() can
/// tell what a load does from an edit made on another thread meanwhile. Kept
/// here because <thread> would add thousands of lines to processor.hpp.
struct StateLoadSlot {
    std::atomic<const void*> processor{nullptr};
    std::atomic<std::thread::id> thread{};
};

namespace {
StateLoadSlot state_load_slots[64];
} // namespace

bool state_loads_on_this_thread(const void* processor) noexcept {
    const auto self = std::this_thread::get_id();
    for (const auto& slot : state_load_slots) {
        if (slot.processor.load(std::memory_order_acquire) == processor &&
            slot.thread.load(std::memory_order_relaxed) == self)
            return true;
    }
    return false;
}

} // namespace detail

StateLoadScope::StateLoadScope(Processor& processor) noexcept : processor_(processor) {
    if (detail::state_load_count.load(std::memory_order_relaxed) != 0 &&
        detail::state_loads_on_this_thread(&processor)) {
        nested_ = true;
        return;
    }
    for (auto& slot : detail::state_load_slots) {
        const void* expected = nullptr;
        if (slot.processor.compare_exchange_strong(expected, &processor,
                                                   std::memory_order_acq_rel)) {
            slot.thread.store(std::this_thread::get_id(), std::memory_order_relaxed);
            detail::state_load_count.fetch_add(1, std::memory_order_relaxed);
            slot_ = &slot;
            const auto generation = processor.state_dirty_generation();
            was_pending_ = processor.consume_state_dirty_flag();
            concurrent_pending_ = processor.state_dirty_generation() != generation;
            return;
        }
    }
}

StateLoadScope::~StateLoadScope() {
    if (nested_)
        return;
    if (slot_ != nullptr) {
        // The thread goes first, so the next load to take this slot is never
        // paired with it.
        slot_->thread.store(std::thread::id{}, std::memory_order_relaxed);
        slot_->processor.store(nullptr, std::memory_order_release);
        detail::state_load_count.fetch_sub(1, std::memory_order_relaxed);
    }
    // If tracking capacity was exhausted, leave the dirty edge alone. We
    // cannot distinguish the load's own flag from an independent edit, so
    // consuming it would lose user work. A pending edge is also preserved
    // when the input contained no Pulp state at all.
    if ((!applied_ || failed_) && was_pending_)
        processor_.flag_state_dirty();
    if (concurrent_pending_)
        processor_.flag_state_dirty();
}

// Out of line, so the declaration (and the vtable layout) is unchanged; the
// body frees the runtime context an adapter published for this instance.
Processor::~Processor() {
    detail::release_runtime_context(this);
}

EditorFactory* Processor::editor_factory() {
    return plugin_editor_factory();
}

std::unique_ptr<view::View> Processor::PULP_FORMAT_LEGACY_VIEW_NAME(create_view)() {
    return nullptr;
}

} // namespace pulp::format
