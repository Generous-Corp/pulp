// Tells what a host state load does from an edit made on another thread.
//
// Its own file because the web modules compile the format sources they need
// directly (PulpWam.cmake, PulpWclap.cmake) and leave format.cpp out.
#include <pulp/format/processor.hpp>

#include <atomic>
#include <thread>

namespace pulp::format {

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

StateLoadScope::StateLoadScope(Processor& processor) noexcept
    : processor_(processor), was_pending_(processor.consume_state_dirty_flag()) {
    for (auto& slot : detail::state_load_slots) {
        const void* expected = nullptr;
        if (slot.processor.compare_exchange_strong(expected, &processor,
                                                   std::memory_order_acq_rel)) {
            slot.thread.store(std::this_thread::get_id(), std::memory_order_relaxed);
            detail::state_load_count.fetch_add(1, std::memory_order_relaxed);
            slot_ = &slot;
            return;
        }
    }
}

StateLoadScope::~StateLoadScope() {
    if (slot_ != nullptr) {
        // The thread goes first, so the next load to take this slot is never
        // paired with it.
        slot_->thread.store(std::thread::id{}, std::memory_order_relaxed);
        slot_->processor.store(nullptr, std::memory_order_release);
        detail::state_load_count.fetch_sub(1, std::memory_order_relaxed);
    } else {
        // More loads at once than slots: nothing told the flags apart.
        processor_.consume_state_dirty_flag();
    }
    if (failed_ && was_pending_)
        processor_.flag_state_dirty();
}

} // namespace pulp::format
