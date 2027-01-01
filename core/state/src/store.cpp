#include <algorithm>
#include <cmath>
#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>
#include <pulp/events/event_loop.hpp>
#include <pulp/events/main_thread_dispatcher.hpp>
#include <pulp/runtime/exceptions.hpp>
#include <pulp/runtime/spsc_queue.hpp>
#include <cassert>
#include <pulp/state/store.hpp>
#include <pulp/state/state_migration.hpp>
#include <pulp/runtime/assert.hpp>
#include <pulp/runtime/log.hpp>
#include <choc/memory/choc_Endianness.h>

namespace pulp::state {

namespace detail {

struct ListenerRegistry : std::enable_shared_from_this<ListenerRegistry> {
    struct Entry {
        std::uint64_t id = 0;
        ParamChangeCallback callback;
        ListenerThread thread = ListenerThread::Main;
        ListenerRestoreBehavior restore_behavior =
            ListenerRestoreBehavior::Silent;
    };

    // Reads the current (live atomic) value for a parameter, or nullopt if
    // the parameter is not (or no longer) registered. Installed by the
    // owning StateStore at construction. drain_main_listeners() uses this
    // so Main listeners settle on the param's latest value even when the
    // RT change queue dropped intermediate updates under overflow, and so a
    // change for an absent parameter is skipped rather than delivering a
    // bogus default.
    std::function<std::optional<float>(ParamID)> value_getter;

    // The getter reads the store's own memory, and a host may destroy the store
    // on another thread while a posted delivery is running. Held for each read
    // through the getter, never across a callback.
    std::mutex value_mutex;

    std::optional<float> live_value(ParamID id) {
        std::lock_guard lock(value_mutex);
        return value_getter ? value_getter(id) : std::nullopt;
    }

    void detach_store() {
        std::lock_guard lock(value_mutex);
        value_getter = nullptr;
    }

    // Expires with the owning store. A callback may destroy the store, while
    // the loop that called it still holds this registry.
    std::weak_ptr<const void> store;

    struct EntryList {
        EntryList() = default;
        explicit EntryList(std::vector<Entry> values)
            : entries(std::move(values)) {
            by_id.reserve(entries.size());
            for (std::size_t i = 0; i < entries.size(); ++i)
                by_id.emplace(entries[i].id, i);
        }

        bool empty() const noexcept { return entries.empty(); }
        std::size_t size() const noexcept { return entries.size(); }
        auto begin() const noexcept { return entries.begin(); }
        auto end() const noexcept { return entries.end(); }

        const Entry* find(std::uint64_t id) const noexcept {
            const auto it = by_id.find(id);
            return it == by_id.end() ? nullptr : &entries[it->second];
        }

        std::vector<Entry> entries;
        std::unordered_map<std::uint64_t, std::size_t> by_id;
    };
    using SharedEntries = std::shared_ptr<const EntryList>;

    // CoW model: mutators rebuild and atomically swap a new shared_ptr.
    // Non-RT notification loads that shared snapshot directly; notify_rt()
    // uses the raw RCU snapshot below so it does not take library locks.
    // entries_mutex is only for add/remove serialization on non-RT threads.
    mutable std::mutex entries_mutex;
    SharedEntries entries;
    std::atomic<std::uint64_t> next_id{1};
    std::atomic<pulp::events::EventLoop*> main_loop{nullptr};

    // RT → main pending changes. set_value_rt() pushes here (single
    // producer = audio thread); pump_listeners() pops (single consumer
    // = main thread). Capacity is chosen for a few hundred milliseconds
    // of dense automation at 60 Hz UI pump cadence; bigger queues just
    // waste memory while the UI is always close to the head.
    struct RtChange {
        ParamID param_id = 0;
        float value = 0.0f;
    };
    static constexpr std::size_t kRtQueueCapacity = 1024;
    pulp::runtime::SpscQueue<RtChange, kRtQueueCapacity> pending_rt;

    // Raw snapshot used only by notify_rt(). std::atomic_load(shared_ptr)
    // may take an internal libstdc++ pthread lock on Linux, which violates
    // the no-lock audio-thread contract. The raw pointer is protected by a
    // tiny RCU-style reader count: add/remove publish a new immutable
    // shared_ptr snapshot, then retain the old snapshot until no RT reader
    // can still hold its raw pointer.
    std::atomic<const EntryList*> rt_entries{nullptr};
    std::atomic<unsigned> rt_readers{0};
    std::vector<SharedEntries> retired_rt_entries;

    struct RtSnapshotLease {
        ListenerRegistry& registry;
        const EntryList* entries = nullptr;

        explicit RtSnapshotLease(ListenerRegistry& r) noexcept
            : registry(r) {
            // Sequentially consistent, like the writer's store and its reader count:
            // otherwise the writer can see no reader while this one still gets the
            // old pointer, and free what it points to.
            registry.rt_readers.fetch_add(1, std::memory_order_seq_cst);
            entries = registry.rt_entries.load(std::memory_order_seq_cst);
        }

        ~RtSnapshotLease() noexcept {
            registry.rt_readers.fetch_sub(1, std::memory_order_acq_rel);
        }

        RtSnapshotLease(const RtSnapshotLease&) = delete;
        RtSnapshotLease& operator=(const RtSnapshotLease&) = delete;
    };

    SharedEntries load_snapshot() const {
        return std::atomic_load_explicit(&entries, std::memory_order_acquire);
    }

    void reclaim_retired_rt_entries_if_idle() {
        if (rt_readers.load(std::memory_order_seq_cst) == 0) {
            retired_rt_entries.clear();
        }
    }

    void publish_snapshot(SharedEntries next, SharedEntries previous) {
        const EntryList* rt_raw = next.get();
        std::atomic_store_explicit(&entries, std::move(next),
                                   std::memory_order_release);
        rt_entries.store(rt_raw, std::memory_order_seq_cst);
        if (previous) retired_rt_entries.push_back(std::move(previous));
        reclaim_retired_rt_entries_if_idle();
    }

    std::uint64_t add(ParamChangeCallback cb, ListenerThread thread,
                      ListenerRestoreBehavior restore_behavior) {
        const auto id = next_id.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(entries_mutex);
        auto current =
            std::atomic_load_explicit(&entries, std::memory_order_acquire);
        std::vector<Entry> copy;
        copy.reserve((current ? current->size() : 0) + 1);
        if (current) copy = current->entries;
        copy.push_back({id, std::move(cb), thread, restore_behavior});
        publish_snapshot(std::make_shared<const EntryList>(std::move(copy)),
                         std::move(current));
        return id;
    }

    void remove(std::uint64_t id) {
        if (id == 0) return;
        std::lock_guard lock(entries_mutex);
        auto current =
            std::atomic_load_explicit(&entries, std::memory_order_acquire);
        if (!current) return;
        std::vector<Entry> copy;
        copy.reserve(current->size());
        for (const auto& e : *current) {
            if (e.id != id) copy.push_back(e);
        }
        if (copy.size() == current->size()) return; // not found
        publish_snapshot(
            copy.empty() ? SharedEntries{}
                         : std::make_shared<const EntryList>(std::move(copy)),
            std::move(current));
    }

    // Re-look-up + invoke at dispatch time so a token reset between
    // EventLoop enqueue and drain cancels the queued call.
    bool invoke_if_present(std::uint64_t entry_id, ParamID param_id, float value) {
        auto snap = load_snapshot();
        if (!snap) return false;
        const auto* entry = snap->find(entry_id);
        if (entry && entry->callback) {
            entry->callback(param_id, value);
            return true;
        }
        // Entry was removed between dispatch and drain — drop the call.
        return false;
    }

    // Whether a listener from @p snap is still registered. An earlier callback
    // of the same loop may have removed it, for example by closing the editor
    // it belongs to.
    bool still_registered(const EntryList& snap, std::uint64_t id) const {
        if (rt_entries.load(std::memory_order_acquire) == &snap)
            return true;
        const auto now = load_snapshot();
        return now && now->find(id) != nullptr;
    }

    // Changes made off the main thread that Main listeners have not heard of.
    // One mark per parameter, so a program that never pumps cannot grow it and
    // nothing overflows. The mark is the order of the first unheard change; 0
    // means none. A deque, because marks must not move when one is added.
    struct Unheard {
        explicit Unheard(ParamID param) : id(param) {}
        const ParamID id;
        std::atomic<std::uint64_t> order{0};
    };
    std::deque<Unheard> unheard;
    std::atomic<std::uint64_t> next_order{0};
    std::atomic<bool> any_unheard{false};
    std::atomic<bool> delivery_posted{false};

    // Marks `index` and posts one delivery to the main thread. The caller has
    // already written the value.
    void tell_main_later(std::size_t index) {
        auto& order = unheard[index].order;
        const auto mine = next_order.fetch_add(1, std::memory_order_relaxed) + 1;
        // Written even when a mark is already there. Either the delivery clears
        // this write and so sees the new value, or it cleared the mark before,
        // and this one stands and brings another delivery.
        auto seen = order.load(std::memory_order_relaxed);
        while (!order.compare_exchange_weak(seen, seen ? seen : mine, std::memory_order_acq_rel,
                                            std::memory_order_relaxed)) {
        }
        any_unheard.exchange(true, std::memory_order_acq_rel);
        post_delivery();
    }

    void post_delivery() {
        if (delivery_posted.exchange(true, std::memory_order_acq_rel))
            return;
        const bool posted =
            pulp::events::MainThreadDispatcher::call_async([weak = weak_from_this()] {
                if (const auto self = weak.lock())
                    self->deliver_unheard();
            });
        // Nobody took it. The marks stay for the next change or pump.
        if (!posted)
            delivery_posted.store(false, std::memory_order_release);
    }

    // Main thread. Calls the Main listeners once for each marked parameter, in
    // the order the parameters first changed, with the value it has now.
    std::size_t deliver_unheard() {
        // Both flags before the marks: a change marked too late to be seen here
        // finds them down and posts another delivery.
        delivery_posted.exchange(false, std::memory_order_acq_rel);
        if (!any_unheard.exchange(false, std::memory_order_acq_rel))
            return 0;
        std::vector<std::pair<std::uint64_t, Unheard*>> due;
        for (auto& mark : unheard) {
            if (const auto order = mark.order.load(std::memory_order_acquire))
                due.emplace_back(order, &mark);
        }
        std::sort(due.begin(), due.end());

        // If a listener throws, its change is spent and the others are not.
        struct Rest {
            ListenerRegistry& registry;
            bool finished = false;
            ~Rest() {
                if (finished)
                    return;
                registry.any_unheard.store(true, std::memory_order_release);
                registry.post_delivery();
            }
        };
        const auto self = shared_from_this();
        Rest rest{*self};
        std::size_t delivered = 0;
        for (const auto& [order, mark] : due) {
            if (store.expired())
                break;
            // Cleared before the value is read, so a write that arrives during
            // the calls below marks the parameter again.
            if (mark->order.exchange(0, std::memory_order_acq_rel) == 0)
                continue; // a listener's own write has delivered it meanwhile
            const auto current = live_value(mark->id);
            const auto snap = load_snapshot();
            if (!current || !snap)
                continue;
            ++delivered;
            for (const auto& entry : *snap) {
                if (!entry.callback || entry.thread != ListenerThread::Main)
                    continue;
                if (store.expired())
                    break;
                // Removed listeners are not called. What this cannot rule out is
                // a listener removed on another thread while it is being called
                // here: removal does not wait, because the remover may hold a
                // lock the listener needs. Remove Main listeners on the main
                // thread.
                if (still_registered(*snap, entry.id))
                    entry.callback(mark->id, *current);
            }
        }
        rest.finished = true;
        return delivered;
    }

    // Whether Main listeners must wait for the main thread. False where nothing
    // can identify it (no backend: headless programs, most tests).
    static bool off_main_thread() {
        return pulp::events::MainThreadDispatcher::has_backend() &&
               !pulp::events::MainThreadDispatcher::is_main_thread();
    }

    // Audio listeners run inline. Main listeners go through the installed
    // EventLoop, or without one run inline on the main thread and are posted to
    // it from any other.
    void notify(ParamID param_id, std::size_t index, float value) {
        auto snap = load_snapshot();
        if (!snap || snap->empty()) return;
        // A callback may destroy the store that owns this registry.
        const auto self = shared_from_this();
        auto* loop = main_loop.load(std::memory_order_acquire);
        bool asked = false;
        bool later = false;
        for (const auto& entry : *snap) {
            if (!entry.callback) continue;
            if (store.expired())
                return;
            if (!still_registered(*snap, entry.id))
                continue;
            if (entry.thread == ListenerThread::Main && loop == nullptr) {
                if (!asked) {
                    asked = true;
                    later = off_main_thread();
                    if (later) {
                        tell_main_later(index);
                    } else {
                        // Earlier changes from other threads are heard first.
                        deliver_unheard();
                        if (store.expired())
                            return;
                        if (!still_registered(*snap, entry.id))
                            continue;
                    }
                }
                if (!later)
                    entry.callback(param_id, value);
            } else if (entry.thread == ListenerThread::Audio) {
                entry.callback(param_id, value);
            } else {
                // Capture weak_ptr + entry id. At drain time we re-look-up
                // by id, so destroying or reset()-ing the ListenerToken
                // between this enqueue and the EventLoop drain cancels
                // the queued call — the queued lambda no longer holds a
                // stale copy of the callback that could fire after the
                // listener was removed.
                //
                // The shared_ptr<ParamChangeCallback> copy that the lambda
                // would otherwise capture allocates on the firing thread;
                // capturing a weak_ptr is also non-trivial, so this path
                // stays unsafe on the audio thread. Use notify_rt() from
                // format-adapter audio callbacks.
                std::weak_ptr<ListenerRegistry> weak_self = weak_from_this();
                const auto entry_id = entry.id;
                loop->dispatch([weak_self, entry_id, param_id, value]() {
                    if (auto self = weak_self.lock()) {
                        self->invoke_if_present(entry_id, param_id, value);
                    }
                });
            }
        }
    }

    // Audio-thread fan-out: Audio listeners fire inline (caller asserts
    // RT-safety), Main listeners are deferred via the SPSC queue and
    // drained by pump_listeners() on the main thread. No EventLoop
    // dispatch lambda is allocated on the audio thread.
    void notify_rt(ParamID param_id, float value) {
        RtSnapshotLease snap(*this);
        bool any_main = false;
        if (snap.entries && !snap.entries->empty()) {
            for (const auto& entry : *snap.entries) {
                if (!entry.callback) continue;
                if (entry.thread == ListenerThread::Audio) {
                    entry.callback(param_id, value);
                } else {
                    any_main = true;
                }
            }
        }
        if (any_main) {
            // Lossy push: if the UI hasn't pumped in a while and the
            // queue is saturated, we drop the queued notification. The
            // atomic value store already happened so the UI will pick
            // up the latest on the next pump anyway; only intermediate
            // animation frames are skipped.
            (void) pending_rt.try_push(RtChange{param_id, value});
        }
    }

    // notify_rt() for a batch of writes under one snapshot lease. `apply`
    // performs the writes and calls the notifier it is given for each one
    // that was applied.
    template <typename Apply> void notify_rt_batch(Apply&& apply) {
        RtSnapshotLease snap(*this);
        const bool has_entries = snap.entries && !snap.entries->empty();
        apply([&](ParamID param_id, float value) {
            if (!has_entries)
                return;
            bool any_main = false;
            for (const auto& entry : *snap.entries) {
                if (!entry.callback)
                    continue;
                if (entry.thread == ListenerThread::Audio)
                    entry.callback(param_id, value);
                else
                    any_main = true;
            }
            if (any_main)
                (void)pending_rt.try_push(RtChange{param_id, value});
        });
    }

    // Drain the RT->main queue and fan changes out to Main listeners.
    //
    // Contract: Main listeners receive CURRENT-VALUE notifications,
    // coalesced to one call per changed parameter per pump. We drain the
    // whole queue, collect the distinct changed param_ids (in first-seen
    // order), then fire each parameter's Main listeners exactly once with
    // a live value read at drain time. Two reasons:
    //   1. Value coherence — under dense automation the queue drops the
    //      newest pushes when full, so the queued value can be stale.
    //      Reading the live atomic guarantees the latest value; the queue
    //      is only the change-signal.
    //   2. Notification coherence — a burst of N writes to one parameter
    //      would otherwise fire N callbacks all carrying the same live
    //      latest value. Coalescing yields a single, correct notification
    //      per changed parameter.
    // Drain runs on the main thread (not RT), so the small allocation for
    // the distinct-id list is acceptable.
    //
    // @return Number of changes drained from the queue (NOT the number of
    //         callbacks fired — coalescing makes those differ).
    std::size_t drain_main_listeners() {
        std::size_t drained = 0;
        std::vector<ParamID> changed;  // distinct, first-seen order
        while (auto change = pending_rt.try_pop()) {
            ++drained;
            if (std::find(changed.begin(), changed.end(), change->param_id) ==
                changed.end()) {
                changed.push_back(change->param_id);
            }
        }
        if (changed.empty()) return drained;

        auto snap = load_snapshot();
        if (!snap || snap->empty()) return drained;
        const auto self = shared_from_this();
        for (const ParamID id : changed) {
            if (store.expired())
                return drained;
            // Read the live value once per changed param. If the param is
            // absent (not / no longer registered), skip it rather than
            // delivering a bogus value.
            const std::optional<float> current = live_value(id);
            if (!current) continue;
            for (const auto& entry : *snap) {
                if (!entry.callback || entry.thread != ListenerThread::Main)
                    continue;
                if (store.expired())
                    return drained;
                if (still_registered(*snap, entry.id))
                    entry.callback(id, *current);
            }
        }
        return drained;
    }

    std::size_t reconcile_restore_listeners(std::span<const ParamInfo> params) {
        const auto snap = load_snapshot();
        if (!snap || snap->empty()) return 0;

        std::vector<std::uint64_t> listener_ids;
        listener_ids.reserve(snap->size());
        for (const auto& entry : *snap) {
            if (entry.callback && entry.thread == ListenerThread::Main
                && entry.restore_behavior == ListenerRestoreBehavior::Reconcile)
                listener_ids.push_back(entry.id);
        }

        // The list belongs to the store, which a listener may destroy.
        std::vector<ParamID> ids;
        ids.reserve(params.size());
        for (const auto& param : params)
            ids.push_back(param.id);

        const auto self = shared_from_this();
        std::size_t invoked = 0;
        for (const ParamID id : ids) {
            if (store.expired())
                return invoked;
            const auto current = live_value(id);
            if (!current) continue;
            for (const auto listener_id : listener_ids) {
                if (store.expired())
                    return invoked;
                if (invoke_if_present(listener_id, id, *current))
                    ++invoked;
            }
        }
        return invoked;
    }

    RtListenerQueueTelemetry rt_queue_telemetry() const {
        const auto telemetry = pending_rt.telemetry();
        return {
            .size_approx = telemetry.size_approx,
            .capacity = telemetry.capacity,
            .overflow_count = telemetry.overflow_count,
        };
    }

    void reset_rt_queue_overflow_count() {
        pending_rt.reset_overflow_count();
    }
};

} // namespace detail

namespace {

float constrain_stored_value(const ParamInfo& param, float value) {
    // Preserve the legacy direct-set behavior for untyped parameters, even
    // when their range carries a compatibility step. Explicit semantic kinds
    // opt into canonical integer/toggle/enum quantization on every write path.
    if (param.kind == ParamKind::Continuous) {
        // std::clamp propagates NaN (all comparisons are false), so a NaN/Inf
        // write would otherwise be stored verbatim and reach the DSP and the
        // serialized preset. Sanitize non-finite input to the declared default
        // first — matching the typed path's guard in constrain_param_value.
        if (!std::isfinite(value)) value = param.range.default_value;
        return std::clamp(value, param.range.min, param.range.max);
    }
    return constrain_param_value(param, value);
}

} // namespace

StateStore::StateStore()
    : registry_(std::make_shared<detail::ListenerRegistry>()) {
    // Let the registry read live parameter values when draining queued
    // RT changes to the main thread (see drain_main_listeners). The
    // getter does the lock-free atomic load and runs only on the main
    // thread. It returns nullopt for an unregistered id so the coalesced
    // drain skips changes for absent parameters. `this` outlives registry_
    // (member declaration order in store.hpp puts the parameter storage
    // before registry_, so registry_ is destroyed first).
    registry_->store = lifetime_;
    registry_->value_getter =
        [this](ParamID id) -> std::optional<float> {
            auto it = id_to_index_.find(id);
            if (it == id_to_index_.end()) return std::nullopt;
            return values_[it->second].get();
        };
}

StateStore::~StateStore() {
    lifetime_.reset();
    registry_->detach_store();
    // Drop permanent tokens BEFORE the registry shared_ptr goes away so
    // their reset() can lock the weak_ptr cleanly. (Member destruction
    // order would handle this anyway, but being explicit makes the
    // dependency obvious to readers.)
    permanent_listener_tokens_.clear();
}

bool StateStore::add_parameter(const ParamInfo& info) {
    if (const auto taken = id_to_index_.find(info.id); taken != id_to_index_.end()) {
        ++duplicate_registrations_;
        runtime::log_error(
            "StateStore: parameter id {} is already registered as '{}'; ignoring the second "
            "registration '{}'. Every parameter needs its own ID.",
            info.id, params_[taken->second].name, info.name);
        return false;
    }
    auto index = params_.size();
    // Clamp the declared default into [min, max] so the stored default is
    // consistent with set_value()/reset_to_default() (both clamp). Without this,
    // a parameter declared with an out-of-range default would serialize an
    // out-of-range value that deserialize() then clamps — a silent state
    // round-trip failure. Clamping the ParamInfo too keeps get_default()/info()
    // reporting the same effective default that the store actually holds.
    ParamInfo clamped = info;
    clamped.range.default_value = constrain_stored_value(info, info.range.default_value);
    // Clamping silently is the right runtime behaviour but the wrong authoring
    // experience: a mistyped default (a dB value against a 0..1 range, a
    // transposed min/max) becomes an unremarkable min or max, and the plug-in
    // just starts up on the wrong value. Say so once, at registration, on the
    // host thread — this is not an audio-thread path.
    // Test the bounds directly rather than "the value changed":
    // constrain_stored_value() also quantizes stepped/enum parameters, and a
    // default that merely snapped to the nearest step is correct authoring, not
    // a mistake worth warning about.
    const float declared = info.range.default_value;
    const bool out_of_range = !std::isfinite(declared) ||
                              declared < info.range.min ||
                              declared > info.range.max;
    if (out_of_range) {
        runtime::log_warn(
            "StateStore: parameter '{}' (id {}) declares default {} outside its "
            "range [{}, {}]; using {} instead",
            info.name, info.id, declared, info.range.min, info.range.max,
            clamped.range.default_value);
    }
    params_.push_back(clamped);
    values_.emplace_back(clamped.range.default_value);
    registry_->unheard.emplace_back(info.id);
    id_to_index_[info.id] = index;
    if (info.id < kDenseIndexLimit) {
        if (dense_index_.size() <= info.id)
            dense_index_.resize(std::size_t(info.id) + 1, kNoDenseIndex);
        dense_index_[info.id] = static_cast<std::uint32_t>(index);
    } else {
        has_sparse_ids_ = true;
    }
    // Cache trigger/momentary params so the audio-thread auto-reset after each
    // block touches only them, allocation-free. A Reset designation implies a
    // trigger (auto_resets()), so it is captured here too.
    if (info.auto_resets()) {
        trigger_indices_.push_back(index);
    }
    return true;
}

void StateStore::add_group(const ParamGroup& group) {
    groups_.push_back(group);
}

ParamReader StateStore::param_reader(ParamID id) const {
    auto it = id_to_index_.find(id);
    if (it == id_to_index_.end())
        return {};
    return ParamReader(this, it->second);
}

std::size_t StateStore::index_of_sparse(ParamID id) const noexcept {
    const auto it = id_to_index_.find(id);
    return it == id_to_index_.end() ? kNoIndex : it->second;
}

float StateStore::get_modulated(ParamID id) const {
    const std::size_t index = index_of(id);
    if (index == kNoIndex)
        return 0.0f;
    // base + mod_offset can leave the declared range (e.g. base near max with
    // positive modulation), and the DSP that reads this must never see an
    // out-of-range value. Clamp to the parameter range; a non-finite offset
    // falls back to the default rather than poisoning the audio path.
    const ParamInfo& param = params_[index];
    const float modulated = values_[index].get_modulated();
    if (!std::isfinite(modulated)) return param.range.default_value;
    return std::clamp(modulated, param.range.min, param.range.max);
}

BaseOffsetValue StateStore::get_base_offset(ParamID id) const {
    const auto it = id_to_index_.find(id);
    if (it == id_to_index_.end())
        return {};
    return values_[it->second].get_base_offset();
}

void StateStore::set_mod_offset(ParamID id, float offset) {
    auto it = id_to_index_.find(id);
    if (it != id_to_index_.end()) {
        if (values_[it->second].get_mod_offset() != offset) {
            const auto older_writers =
                active_state_writers_.fetch_add(1, std::memory_order_acq_rel);
            const auto generation = advance_state_generation();
            values_[it->second].set_mod_versioned_if_newer(
                offset, generation, older_writers + 1);
            active_state_writers_.fetch_sub(1, std::memory_order_release);
        }
    }
}

void StateStore::add_mod_offset(ParamID id, float delta) {
    auto it = id_to_index_.find(id);
    if (it != id_to_index_.end()) {
        if (delta != 0.0f) {
            const auto older_writers =
                active_state_writers_.fetch_add(1, std::memory_order_acq_rel);
            const auto generation = advance_state_generation();
            values_[it->second].set_mod_versioned_if_newer(
                values_[it->second].get_mod_offset() + delta, generation,
                older_writers + 1);
            active_state_writers_.fetch_sub(1, std::memory_order_release);
        }
    }
}

void StateStore::reset_all_mod() {
    const bool changed = std::ranges::any_of(
        values_, [](const ParamValue& value) { return value.get_mod_offset() != 0.0f; });
    if (!changed) return;
    active_state_writers_.fetch_add(1, std::memory_order_acq_rel);
    for (auto& value : values_) {
        if (value.get_mod_offset() == 0.0f) continue;
        const auto generation = advance_state_generation();
        value.set_mod_versioned_if_newer(
            0.0f, generation,
            active_state_writers_.load(std::memory_order_acquire) + 1);
    }
    active_state_writers_.fetch_sub(1, std::memory_order_release);
}

void StateStore::set_value(ParamID id, float value) {
    const std::size_t index = index_of(id);
    if (index == kNoIndex)
        return;
    auto& param = params_[index];
    float clamped = constrain_stored_value(param, value);
    const auto older_writers =
        active_state_writers_.fetch_add(1, std::memory_order_acq_rel);
    const auto generation = advance_state_generation();
    const bool applied =
        values_[index].set_packed_revisioned(clamped, generation, older_writers + 1);
    active_state_writers_.fetch_sub(1, std::memory_order_release);

    // Wait-free fan-out: notify() does a single atomic pointer load and
    // iterates the const snapshot. Audio listeners run inline; Main
    // listeners run on the main thread, which allocates when it is not this
    // one (audio-thread callers must use set_value_rt() instead).
    if (applied && registry_)
        registry_->notify(id, index, clamped);
}

void StateStore::set_values_rt(std::span<const ParamWrite> writes) {
    if (writes.empty())
        return;
    const auto older_writers = active_state_writers_.fetch_add(1, std::memory_order_acq_rel);
    const auto apply = [&](auto&& notify) {
        for (const auto& write : writes) {
            const std::size_t index = index_of(write.id);
            if (index == kNoIndex)
                continue;
            const float clamped = constrain_stored_value(params_[index], write.value);
            // Each write takes its own generation, in batch order, so a later
            // write to the same parameter wins, and so does a host write that
            // follows one an Audio listener made earlier in the batch.
            if (values_[index].set_packed_revisioned(clamped, advance_state_generation(),
                                                     older_writers + 1))
                notify(write.id, clamped);
        }
    };
    if (registry_)
        registry_->notify_rt_batch(apply);
    else
        apply([](ParamID, float) {});
    active_state_writers_.fetch_sub(1, std::memory_order_release);
}

void StateStore::set_value_rt(ParamID id, float value) {
    const std::size_t index = index_of(id);
    if (index == kNoIndex)
        return;
    auto& param = params_[index];
    float clamped = constrain_stored_value(param, value);
    const auto older_writers =
        active_state_writers_.fetch_add(1, std::memory_order_acq_rel);
    const auto generation = advance_state_generation();
    const bool applied =
        values_[index].set_packed_revisioned(clamped, generation, older_writers + 1);
    active_state_writers_.fetch_sub(1, std::memory_order_release);
    if (applied && registry_) registry_->notify_rt(id, clamped);
}

void StateStore::set_normalized_rt(ParamID id, float normalized) {
    auto it = id_to_index_.find(id);
    if (it == id_to_index_.end()) return;
    auto value = params_[it->second].range.denormalize(normalized);
    set_value_rt(id, value);
}

std::optional<ParameterFeedbackBaseline>
StateStore::capture_feedback_baseline(ParamID id) const noexcept {
    const auto it = id_to_index_.find(id);
    if (it == id_to_index_.end())
        return std::nullopt;
    return ParameterFeedbackBaseline{this, id, values_[it->second].versioned_value()};
}

ConditionalParameterApplyResult
StateStore::set_value_rt_if_baseline(const ParameterFeedbackBaseline& baseline, float value) {
    if (!baseline.valid() || baseline.owner_ != this)
        return {ConditionalParameterApplyStatus::InvalidParameter, 0};
    const auto it = id_to_index_.find(baseline.id());
    if (it == id_to_index_.end())
        return {ConditionalParameterApplyStatus::InvalidParameter, 0};

    const auto index = it->second;
    const auto clamped = constrain_stored_value(params_[index], value);
    auto expected = baseline.packed_identity();
    active_state_writers_.fetch_add(1, std::memory_order_acq_rel);
    const auto generation = advance_state_generation();
    const bool applied = values_[index].compare_exchange_packed(expected, clamped, generation);
    active_state_writers_.fetch_sub(1, std::memory_order_release);
    if (!applied)
        return {ConditionalParameterApplyStatus::Conflict, values_[index].versioned_value()};

    if (registry_)
        registry_->notify_rt(baseline.id(), clamped);
    return {ConditionalParameterApplyStatus::Applied, expected};
}

std::size_t StateStore::pump_listeners() {
    const auto alive = lifetime();
    std::size_t drained = registry_ ? registry_->deliver_unheard() : 0;
    if (!alive.expired() && registry_)
        drained += registry_->drain_main_listeners();
    if (!alive.expired())
        service_modulation_watchers();
    return drained;
}

void StateStore::set_display_modulation(ParamID id, float plain_value) noexcept {
    auto it = id_to_index_.find(id);
    if (it == id_to_index_.end())
        return;
    values_[it->second].set_display_modulation(plain_value);
}

void StateStore::clear_display_modulation(ParamID id) noexcept {
    auto it = id_to_index_.find(id);
    if (it == id_to_index_.end())
        return;
    values_[it->second].clear_display_modulation();
}

std::optional<float> StateStore::displayed_modulation(ParamID id) const noexcept {
    auto it = id_to_index_.find(id);
    if (it == id_to_index_.end())
        return std::nullopt;
    const auto& value = values_[it->second];
    const auto& range = params_[it->second].range;
    const float published = value.display_modulation();
    if (std::isfinite(published))
        return range.normalize(std::clamp(published, range.min, range.max));
    const float offset = value.get_mod_offset();
    if (offset == 0.0f || !std::isfinite(offset))
        return std::nullopt;
    return range.normalize(std::clamp(value.get_modulated(), range.min, range.max));
}

StateStore::ModulationWatch
StateStore::watch_modulation(ParamID id, std::function<void(std::optional<float>)> on_change) {
    auto& watchers = *modulation_watchers_;
    ModulationWatchers::Entry entry;
    entry.id = watchers.next_id++;
    entry.param = id;
    entry.on_change = std::move(on_change);
    entry.last = displayed_modulation(id);
    if (entry.last && entry.on_change)
        entry.on_change(entry.last);
    const auto token = entry.id;
    watchers.entries.push_back(std::move(entry));
    return ModulationWatch(modulation_watchers_, token);
}

void StateStore::service_modulation_watchers() {
    // Iterate by index over a snapshot of ids: a callback may unwatch (drop
    // its own token), watch something new, or destroy this store.
    const auto alive = lifetime();
    const auto watchers = modulation_watchers_;
    auto& entries = watchers->entries;
    for (std::size_t i = 0; i < entries.size() && !alive.expired(); ++i) {
        const auto now = displayed_modulation(entries[i].param);
        const auto& last = entries[i].last;
        const bool same = (!now && !last) || (now && last && std::abs(*now - *last) < 1.0e-5f);
        if (same)
            continue;
        entries[i].last = now;
        auto callback = entries[i].on_change; // survives the entry being erased
        if (callback)
            callback(now);
    }
}

std::size_t StateStore::reconcile_restore_listeners() {
    if (!registry_) return 0;
    const auto revision = state_restore_revision_.load(std::memory_order_acquire);
    auto reconciled =
        reconciled_state_restore_revision_.load(std::memory_order_acquire);
    while (reconciled != revision) {
        if (reconciled_state_restore_revision_.compare_exchange_weak(
                reconciled, revision, std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return registry_->reconcile_restore_listeners(params_);
        }
    }
    return 0;
}

RtListenerQueueTelemetry StateStore::rt_listener_queue_telemetry() const {
    if (!registry_) return {};
    return registry_->rt_queue_telemetry();
}

void StateStore::reset_rt_listener_queue_overflow_count() {
    if (registry_) registry_->reset_rt_queue_overflow_count();
}

float StateStore::get_normalized(ParamID id) const {
    const std::size_t i = index_of(id);
    if (i == kNoIndex)
        return 0.0f;
    return values_[i].get_normalized(params_[i].range);
}

void StateStore::set_normalized(ParamID id, float normalized) {
    auto it = id_to_index_.find(id);
    if (it == id_to_index_.end()) return;
    auto value = params_[it->second].range.denormalize(normalized);
    set_value(id, value);
}

std::uint64_t StateStore::advance_state_generation() noexcept {
    return state_generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
}

ParameterGestureApplyResult StateStore::apply_normalized_gesture_if_generation(
    std::uint64_t expected_generation, ParamID id, float normalized) {
    const auto found = id_to_index_.find(id);
    if (found == id_to_index_.end())
        return {ParameterGestureApplyStatus::InvalidParameter, state_generation()};
    if (expected_generation == std::numeric_limits<std::uint64_t>::max())
        return {ParameterGestureApplyStatus::GenerationConflict, expected_generation};

    const auto index = found->second;
    auto expected_value = values_[index].versioned_value();
    const float previous = ParamValue::value_from_versioned(expected_value);
    const float desired = constrain_stored_value(
        params_[index], params_[index].range.denormalize(normalized));
    auto observed = expected_generation;
    const auto reserved = expected_generation + 1;
    active_state_writers_.fetch_add(1, std::memory_order_acq_rel);
    if (!state_generation_.compare_exchange_strong(
            observed, reserved, std::memory_order_acq_rel,
            std::memory_order_acquire)) {
        active_state_writers_.fetch_sub(1, std::memory_order_release);
        return {ParameterGestureApplyStatus::GenerationConflict, observed};
    }

    bool gesture_acquired = false;
    bool value_written = false;
    bool callback_failed = false;
    PULP_TRY {
        acquire_gesture(id);
        gesture_acquired = true;
        if (state_generation() == reserved) {
            value_written =
                values_[index].compare_exchange_packed(expected_value, desired, reserved);
            if (value_written && registry_)
                registry_->notify(id, index, desired);
        }
        release_gesture(id);
        gesture_acquired = false;
    } PULP_CATCH_ALL {
        callback_failed = true;
        if (gesture_acquired) {
            PULP_TRY {
                release_gesture(id);
            } PULP_CATCH_ALL {
            }
        }
    }

    const bool concurrent = state_generation() != reserved;
    const auto applied_value = expected_value;
    const bool control_value_current = values_[index].versioned_value() == applied_value;
    const bool sole_writer =
        active_state_writers_.load(std::memory_order_acquire) == 1;
    if (!callback_failed && value_written && !concurrent &&
        control_value_current && sole_writer) {
        active_state_writers_.fetch_sub(1, std::memory_order_release);
        return {ParameterGestureApplyStatus::Applied, reserved};
    }

    bool rolled_back = !value_written;
    if (value_written && callback_failed && !concurrent && sole_writer &&
        control_value_current) {
        auto rollback_expected = applied_value;
        auto rollback_observed = reserved;
        const auto rollback_generation = reserved + 1;
        const bool rollback_reserved = state_generation_.compare_exchange_strong(
            rollback_observed, rollback_generation, std::memory_order_acq_rel,
            std::memory_order_acquire);
        if (rollback_reserved) {
            rolled_back = values_[index].compare_exchange_packed(rollback_expected, previous,
                                                                 rollback_generation);
        }
        if (rolled_back) {
            PULP_TRY {
                if (registry_)
                    registry_->notify(id, index, previous);
            } PULP_CATCH_ALL {
                callback_failed = true;
            }
        }
    }
    const auto current = state_generation();
    active_state_writers_.fetch_sub(1, std::memory_order_release);
    if (callback_failed) {
        return {rolled_back ? ParameterGestureApplyStatus::CallbackFailureRolledBack
                            : ParameterGestureApplyStatus::CallbackFailureUnknown,
                current};
    }
    return {ParameterGestureApplyStatus::ConcurrentMutation, current};
}

float StateStore::get_default(ParamID id) const {
    auto it = id_to_index_.find(id);
    if (it == id_to_index_.end()) return 0.0f;
    return params_[it->second].range.default_value;
}

void StateStore::reset_to_default(ParamID id) {
    set_value(id, get_default(id));
}

void StateStore::reset_all_to_defaults() {
    for (const auto& p : params_) {
        set_value(p.id, p.range.default_value);
    }
}

bool StateStore::reset_triggers_rt(std::span<float> captured_values) {
    bool writing = false;
    bool any = false;
    for (auto index : trigger_indices_) {
        // add_parameter refuses a repeated ID (see duplicate_registrations()), so
        // every cached trigger index is the one live slot for its ID. The lookup
        // below is purely defensive: it keeps a stale index from writing to a
        // slot no reader resolves if that invariant is ever broken.
        const auto live = id_to_index_.find(params_[index].id);
        if (live == id_to_index_.end() || live->second != index) continue;
        // Write straight to the lock-free atomic: RT-safe, no allocation, no
        // listener dispatch. The host/UI already observed the raised value
        // during the block; this returns the control to its resting default.
        const auto default_value = params_[index].range.default_value;
        if (values_[index].get() != default_value) {
            if (!writing) {
                active_state_writers_.fetch_add(1, std::memory_order_acq_rel);
                writing = true;
            }
            const auto generation = advance_state_generation();
            if (values_[index].set_packed_revisioned(
                    default_value, generation,
                    active_state_writers_.load(std::memory_order_acquire) + 1)) {
                if (index < captured_values.size())
                    captured_values[index] = default_value;
                any = true;
            }
        }
    }
    if (writing)
        active_state_writers_.fetch_sub(1, std::memory_order_release);
    return any;
}

const ParamInfo* StateStore::info(ParamID id) const {
    const std::size_t index = index_of(id);
    return index == kNoIndex ? nullptr : &params_[index];
}

bool StateStore::set_parameter_display_name(ParamID id, std::string name) {
    const auto registered = id_to_index_.find(id);
    if (registered == id_to_index_.end()) return false;

    const std::string& authored = params_[registered->second].name;
    std::lock_guard lock(parameter_display_mutex_);
    auto current = std::atomic_load_explicit(
        &parameter_display_names_, std::memory_order_acquire);
    const auto existing = current ? current->find(id) : ParameterDisplayNames::const_iterator{};
    const std::string old_name =
        current && existing != current->end() ? existing->second : authored;
    const std::string new_name = name.empty() ? authored : name;
    if (new_name == old_name) return false;

    auto next = std::make_shared<ParameterDisplayNames>(
        current ? *current : ParameterDisplayNames{});
    if (name.empty() || name == authored)
        next->erase(id);
    else
        (*next)[id] = std::move(name);
    std::atomic_store_explicit(
        &parameter_display_names_,
        std::shared_ptr<const ParameterDisplayNames>(std::move(next)),
        std::memory_order_release);
    parameter_display_revision_.fetch_add(1, std::memory_order_release);
    return true;
}

std::string StateStore::parameter_display_name(ParamID id) const {
    const auto* parameter = info(id);
    if (!parameter) return {};
    auto names = std::atomic_load_explicit(
        &parameter_display_names_, std::memory_order_acquire);
    if (names) {
        const auto it = names->find(id);
        if (it != names->end()) return it->second;
    }
    return parameter->name;
}

namespace {

// Detect (and, in debug, assert) a gesture entry point being driven off the
// host main thread. Gesture callbacks forward to host beginEdit/endEdit-style
// undo grouping, which is main-thread-only. When no backend is registered
// (every headless test) this is inert, so tests that legitimately drive
// gestures inline never trip it. Zero cost in release beyond one atomic load
// via has_backend().
bool gesture_off_main_thread() {
    return events::MainThreadDispatcher::has_backend() &&
           !events::MainThreadDispatcher::is_main_thread();
}

} // namespace

void StateStore::begin_gesture(ParamID id) {
    if (gesture_off_main_thread()) {
        gesture_thread_violations_.fetch_add(1, std::memory_order_relaxed);
        assert(false && "StateStore::begin_gesture called off the host main "
                        "thread; use run_gesture_on_main()");
    }
    // A retired realm can leave its host end queued until the next UI pump.
    // Close that old bracket before a replacement realm opens the same
    // parameter, otherwise the queued end would terminate the new gesture.
    // The host may destroy this store there.
    const auto alive = lifetime();
    flush_deferred_gesture_release(id);
    if (alive.expired())
        return;
    // Preserve the direct API's duplicate-suppression contract while sharing
    // host ownership with lease-based editor bindings.
    if (!direct_gestures_.insert(id).second) return;
    if (open_gestures_.insert(id).second && on_begin_gesture_)
        on_begin_gesture_(id);
}

void StateStore::end_gesture(ParamID id) {
    if (gesture_off_main_thread()) {
        gesture_thread_violations_.fetch_add(1, std::memory_order_relaxed);
        assert(false && "StateStore::end_gesture called off the host main "
                        "thread; use run_gesture_on_main()");
    }
    // Only release the direct owner's share. A live editor lease keeps the
    // host gesture open until its final release.
    if (direct_gestures_.erase(id) == 0) return;
    if (gesture_leases_.find(id) != gesture_leases_.end()) return;
    if (open_gestures_.erase(id) != 0 && on_end_gesture_)
        on_end_gesture_(id);
}

void StateStore::acquire_gesture(ParamID id) {
    // See begin_gesture(): replacement leases must not overtake a queued end
    // for the same host parameter. The host may destroy this store there.
    const auto alive = lifetime();
    flush_deferred_gesture_release(id);
    if (alive.expired())
        return;
    auto& leases = gesture_leases_[id];
    if (leases++ != 0) return;
    const bool opened = open_gestures_.insert(id).second;
    PULP_TRY {
        if (opened && on_begin_gesture_)
            on_begin_gesture_(id);
    } PULP_CATCH_ALL {
        if (opened) open_gestures_.erase(id);
        if (--leases == 0) gesture_leases_.erase(id);
#if defined(__cpp_exceptions) && __cpp_exceptions
        throw;
#endif
    }
}

void StateStore::release_gesture(ParamID id) {
    const auto found = gesture_leases_.find(id);
    if (found == gesture_leases_.end()) return;
    if (--found->second != 0) return;
    gesture_leases_.erase(found);
    if (direct_gestures_.find(id) != direct_gestures_.end()) return;
    if (open_gestures_.erase(id) != 0 && on_end_gesture_)
        on_end_gesture_(id);
}

void StateStore::defer_gesture_release(ParamID id) {
    const auto found = gesture_leases_.find(id);
    if (found == gesture_leases_.end()) return;
    const bool final_lease = found->second == 1;
    const bool should_end = final_lease &&
        direct_gestures_.find(id) == direct_gestures_.end() &&
        open_gestures_.find(id) != open_gestures_.end() &&
        static_cast<bool>(on_end_gesture_);
    // Allocate before mutating lease/open state. If allocation fails, the
    // caller can still abandon a deadline reset with the gesture intact.
    if (should_end)
        deferred_gesture_releases_.push_back(id);
    if (!final_lease) {
        --found->second;
        return;
    }
    gesture_leases_.erase(found);
    if (direct_gestures_.find(id) == direct_gestures_.end())
        open_gestures_.erase(id);
}

void StateStore::flush_deferred_gesture_releases() noexcept {
    const auto alive = lifetime();
    auto pending = std::move(deferred_gesture_releases_);
    deferred_gesture_releases_.clear();
    for (const auto id : pending) {
        // The host may have destroyed this store on the previous end.
        if (alive.expired())
            return;
#if defined(__cpp_exceptions)
        try {
#endif
            if (on_end_gesture_)
                on_end_gesture_(id);
#if defined(__cpp_exceptions)
        } catch (...) {
            // Bookkeeping was already closed when the release was deferred.
            // One hostile host callback must not suppress later queued ends.
        }
#endif
    }
}

void StateStore::flush_deferred_gesture_release(ParamID id) noexcept {
    const auto found = std::find(
        deferred_gesture_releases_.begin(),
        deferred_gesture_releases_.end(),
        id);
    if (found == deferred_gesture_releases_.end()) return;
    deferred_gesture_releases_.erase(found);
#if defined(__cpp_exceptions)
    try {
#endif
        if (on_end_gesture_)
            on_end_gesture_(id);
#if defined(__cpp_exceptions)
    } catch (...) {
        // The retired owner's bookkeeping is already closed. Match the bulk
        // flush contract: a hostile host callback cannot strand later work.
    }
#endif
}

void StateStore::release_open_gestures() {
    if (gesture_off_main_thread()) {
        gesture_thread_violations_.fetch_add(1, std::memory_order_relaxed);
        assert(false && "StateStore::release_open_gestures called off the host "
                        "main thread; call it from the editor-teardown path");
    }
    if (direct_gestures_.empty()) return;
    // Release direct owners only. Live WidgetBridge leases belong to their
    // respective editors and remain open until those bridges tear down.
    auto held = std::move(direct_gestures_);
    direct_gestures_.clear();
    for (auto it = held.begin(); it != held.end();) {
        if (gesture_leases_.find(*it) != gesture_leases_.end())
            it = held.erase(it);
        else
            ++it;
    }
    for (const ParamID id : held)
        open_gestures_.erase(id);
    const auto alive = lifetime();
    for (const ParamID id : held) {
        // The host may have destroyed this store on the previous end.
        if (alive.expired() || !on_end_gesture_)
            return;
        on_end_gesture_(id);
    }
}

void StateStore::run_gesture_on_main(std::function<void()> gesture) {
    if (!gesture) return;
    // Marshal only when a real host backend is registered AND we are off its
    // thread. Otherwise run inline: either we are already on the main thread,
    // or this is a headless context with no backend to post to. call_async
    // swallows exceptions so they cannot escape into a native event queue.
    if (events::MainThreadDispatcher::has_backend() &&
        !events::MainThreadDispatcher::is_main_thread()) {
        events::MainThreadDispatcher::call_async(std::move(gesture));
    } else {
        gesture();
    }
}

void StateStore::set_main_loop(pulp::events::EventLoop* loop) {
    if (registry_) {
        registry_->main_loop.store(loop, std::memory_order_release);
    }
}

ListenerToken StateStore::add_listener(ParamChangeCallback callback,
                                       ListenerThread thread,
                                       ListenerRestoreBehavior restore_behavior) {
    if (!registry_) return ListenerToken{};
    const auto id =
        registry_->add(std::move(callback), thread, restore_behavior);
    return ListenerToken(std::weak_ptr<detail::ListenerRegistry>(registry_), id);
}

ListenerToken StateStore::add_listener(ParamChangeCallback callback,
                                       ListenerThread thread) {
    return add_listener(std::move(callback), thread,
                        ListenerRestoreBehavior::Silent);
}

ListenerToken StateStore::add_audio_listener(ParamChangeCallback callback) {
    return add_listener(std::move(callback), ListenerThread::Audio);
}

void StateStore::remove_listener(ListenerToken& token) {
    token.reset();
}

void StateStore::add_listener(ParamChangeCallback callback) {
    // Legacy permanent-listener entry: behaves like the pre-token API
    // (inline call on the firing thread, no removal). Internally we
    // still go through the registry and stash the token so the modern
    // notify() machinery is the single fan-out path. Migrating callers
    // to the token-returning overload lets them remove the listener.
    auto token = add_listener(std::move(callback), ListenerThread::Audio);
    permanent_listener_tokens_.push_back(std::move(token));
}

bool StateStore::register_state_migration(
    uint32_t from_version,
    uint32_t to_version,
    StateMigrationRegistry::MigrationFn migration) {
    return migrations_.register_migration(from_version, to_version,
                                          std::move(migration));
}

void StateStore::copy_state_migrations_from(const StateStore& source) {
    migrations_ = source.migrations_;
}

// ─── ListenerToken ──────────────────────────────────────────────────────────

ListenerToken::ListenerToken(std::weak_ptr<detail::ListenerRegistry> registry,
                             std::uint64_t id) noexcept
    : registry_(std::move(registry)), id_(id) {}

ListenerToken::ListenerToken(ListenerToken&& other) noexcept
    : registry_(std::move(other.registry_)), id_(other.id_) {
    other.id_ = 0;
}

ListenerToken& ListenerToken::operator=(ListenerToken&& other) noexcept {
    if (this != &other) {
        reset();
        registry_ = std::move(other.registry_);
        id_ = other.id_;
        other.id_ = 0;
    }
    return *this;
}

ListenerToken::~ListenerToken() {
    reset();
}

void ListenerToken::reset() noexcept {
    if (id_ == 0) {
        registry_.reset();
        return;
    }
    if (auto reg = registry_.lock()) {
        reg->remove(id_);
    }
    registry_.reset();
    id_ = 0;
}

// ── Serialization ──────────────────────────────────────────────────────────
// Binary format:
//   Header: "PULP" (4 bytes) + version (uint32) + param_count (uint32)
//   Per-param: id (uint32) + value (float)
//   Footer: CRC32 (uint32)

static uint32_t crc32_simple(const uint8_t* data, std::size_t len) {
    uint32_t crc = 0xFFFFFFFF;
    for (std::size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int j = 0; j < 8; ++j) {
            const uint32_t mask = (crc & 1u) ? 0xFFFFFFFFu : 0u;
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

std::vector<uint8_t> StateStore::serialize() const {
    std::vector<uint8_t> out;
    auto count = static_cast<uint32_t>(params_.size());

    // Header
    out.push_back('P'); out.push_back('U'); out.push_back('L'); out.push_back('P');

    auto write_u32 = [&](uint32_t v) {
        uint8_t buf[4];
        choc::memory::writeLittleEndian(buf, v);
        out.insert(out.end(), buf, buf + 4);
    };

    auto write_float = [&](float v) {
        uint8_t buf[4];
        choc::memory::writeLittleEndian(buf, v);
        out.insert(out.end(), buf, buf + 4);
    };

    write_u32(state_version_);
    write_u32(count);

    // Parameters
    for (std::size_t i = 0; i < params_.size(); ++i) {
        write_u32(params_[i].id);
        write_float(values_[i].get());
    }

    // CRC
    auto crc = crc32_simple(out.data(), out.size());
    write_u32(crc);

    return out;
}

bool StateStore::deserialize(std::span<const uint8_t> data) {
    if (data.size() < 16) return false; // Minimum: header(4) + version(4) + count(4) + crc(4)

    std::vector<uint8_t> migrated_storage;
    if (auto serialized_version = serialized_state_version(data);
        serialized_version.has_value() && *serialized_version != state_version_) {
        if (*serialized_version > state_version_) {
            return false;
        }

        auto migrated = migrations_.migrate(data, state_version_);
        if (migrated.has_value()) {
            migrated_storage = std::move(*migrated);
            data = migrated_storage;
        } else if (migrations_.has_migration_from(*serialized_version)) {
            return false;
        }
    }

    // Check magic
    if (data[0] != 'P' || data[1] != 'U' || data[2] != 'L' || data[3] != 'P')
        return false;

    // Verify CRC
    auto payload_size = data.size() - 4;
    auto stored_crc = choc::memory::readLittleEndian<uint32_t>(data.data() + payload_size);
    auto computed_crc = crc32_simple(data.data(), payload_size);
    if (stored_crc != computed_crc) return false;

    // Read header
    uint32_t version = choc::memory::readLittleEndian<uint32_t>(data.data() + 4);
    if (version > state_version_) return false; // reject future versions we can't parse
    uint32_t count = choc::memory::readLittleEndian<uint32_t>(data.data() + 8);

    constexpr std::size_t header_size = 12;
    constexpr std::size_t param_size = 8;
    if (count > (payload_size - header_size) / param_size ||
        payload_size != header_size + static_cast<std::size_t>(count) * param_size)
        return false;

    // Count every payload occurrence per addressed slot before writing. A
    // duplicate ID consumes one packed revision per occurrence, so checking
    // only the first occurrence would allow a later write to exhaust and be
    // silently ignored while deserialize() reports success.
    std::unordered_map<ParamID, std::uint32_t> payload_occurrences;
    payload_occurrences.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto offset = header_size + static_cast<std::size_t>(i) * param_size;
        const ParamID id = choc::memory::readLittleEndian<uint32_t>(data.data() + offset);
        const auto it = id_to_index_.find(id);
        if (it != id_to_index_.end())
            ++payload_occurrences[id];
    }
    for (const auto& [id, occurrences] : payload_occurrences) {
        const auto it = id_to_index_.find(id);
        if (it != id_to_index_.end() && !values_[it->second].revisions_available(occurrences))
            return false;
    }

    // Claim the restore generation before exposing any restored value so an
    // optimistic control writer cannot commit against the pre-restore state.
    active_state_writers_.fetch_add(1, std::memory_order_acq_rel);

    // Read parameters
    bool wrote_parameter = false;
    std::size_t offset = header_size;
    for (uint32_t i = 0; i < count; ++i) {
        ParamID id = choc::memory::readLittleEndian<uint32_t>(data.data() + offset);
        float value = choc::memory::readLittleEndian<float>(data.data() + offset + 4);
        offset += param_size;

        // Only set if we know this parameter (forward compatibility)
        auto it = id_to_index_.find(id);
        if (it != id_to_index_.end()) {
            const auto index = it->second;
            const auto restore_generation = advance_state_generation();
            values_[index].set_packed_revisioned(
                constrain_stored_value(params_[index], value), restore_generation,
                active_state_writers_.load(std::memory_order_acquire) + 1);
            wrote_parameter = true;
        }
    }

    if (!wrote_parameter) advance_state_generation();

    state_restore_revision_.fetch_add(1, std::memory_order_release);
    active_state_writers_.fetch_sub(1, std::memory_order_release);
    return true;
}

} // namespace pulp::state
