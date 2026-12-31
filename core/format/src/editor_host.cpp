// editor_host.cpp — the default ParamPort over a StateStore. See
// editor_host.hpp for the contract.

#include <pulp/format/editor_host.hpp>

#include <pulp/format/host_parameter_edit.hpp>

#include <pulp/runtime/log.hpp>
#include <pulp/state/listener_token.hpp>
#include <pulp/state/store.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>
#include <unordered_map>
namespace pulp::format {

std::string_view Editor::attach_error() const noexcept {
    const auto* diagnostics = dynamic_cast<const EditorAttachDiagnostics*>(this);
    return diagnostics ? diagnostics->attach_failure_reason() : std::string_view{};
}

namespace detail {

namespace {
std::atomic<std::uint64_t> g_param_port_listener_resets{0};
}

// Listener tokens a StateStoreParamPort has reset, process-wide. For tests
// that prove each registration is reset exactly once.
std::uint64_t param_port_listener_resets() {
    return g_param_port_listener_resets.load();
}

} // namespace detail

namespace {

// The store calls running on this thread, innermost first, and the port state
// each belongs to. The host can close the editor, or destroy the plug-in, in a
// callback that such a call makes; disconnect() then runs inside the call and
// must not wait for it.
struct PortStoreCall {
    explicit PortStoreCall(const void* port_state) : link(port_state), outer(innermost) {
        innermost = this;
    }
    ~PortStoreCall() {
        innermost = outer;
    }
    PortStoreCall(const PortStoreCall&) = delete;
    PortStoreCall& operator=(const PortStoreCall&) = delete;

    static int running_on(const void* port_state) {
        int calls = 0;
        for (const PortStoreCall* call = innermost; call != nullptr; call = call->outer)
            calls += call->link == port_state;
        return calls;
    }

    const void* link;
    PortStoreCall* outer;
    static thread_local PortStoreCall* innermost;
};
thread_local PortStoreCall* PortStoreCall::innermost = nullptr;

// One listener registration, reset exactly once: by the subscription that
// owns it or by disconnect(), whichever claims it first. Both may run at once
// on different threads.
struct Registration {
    explicit Registration(state::ListenerToken t) : token(std::move(t)) {}
    void reset_once() {
        if (claimed.exchange(true))
            return;
        token.reset();
        detail::g_param_port_listener_resets.fetch_add(1);
    }
    state::ListenerToken token;
    std::atomic<bool> claimed{false};
};

} // namespace

// The port's state, shared with its subscriptions so one can be cancelled
// after the port is gone.
//
// The lock guards only this state: the port never calls the store while
// holding it. A call into the store can reach the host (gesture and value
// callbacks), and the host may hold its own lock while it disposes of the
// plug-in, which takes this lock through `disconnect()`; calling out under
// this lock could deadlock the two. Instead each store call registers itself
// as a user, and `disconnect()` cuts the store off and then waits for the
// users already inside it, so the store is never touched once disconnect()
// returns. The lock is recursive because a host callback may re-enter the
// port. It may also destroy the port, so every method that calls the store
// holds this state itself and does not use `this` afterwards.
struct StateStoreParamPort::Link {
    mutable std::recursive_mutex mutex;
    mutable std::condition_variable_any idle;
    state::StateStore* store = nullptr;
    // A host that closes the editor first and then destroys the plug-in leaves
    // no session to disconnect the port, so a call still running must learn from
    // the store itself that it is gone.
    std::weak_ptr<const void> store_lifetime;
    mutable int users = 0;
    // The port is gone. Its store may live on.
    bool closed = false;
    // The editor is out of its window (refuse_edits()).
    bool refused = false;
    std::unordered_map<state::ParamID, int> held;
    std::vector<std::shared_ptr<Registration>> tokens;
    // The parameter list as it was when the port was made, so the pointers
    // params() and info() hand out stay valid for the port's lifetime, store
    // or no store.
    std::vector<state::ParamInfo> infos;
    std::vector<state::ParamGroup> groups;

    // Run `use` on the store, outside the lock. False when disconnected. The
    // caller keeps this object alive (`const auto link = link_`).
    template <typename Use> bool with_store(Use&& use) const {
        state::StateStore* current = nullptr;
        {
            std::lock_guard lock(mutex);
            if (!connected())
                return false;
            current = store;
            ++users;
        }
        {
            const PortStoreCall call(this);
            use(*current);
        }
        std::lock_guard lock(mutex);
        // Every time, not only at zero: a disconnect() that runs inside calls of
        // its own thread waits for the others only.
        --users;
        idle.notify_all();
        return true;
    }

    // Whether the store may still be used. False inside a store call whose host
    // callback disconnected the port or destroyed the store.
    bool connected() const {
        std::lock_guard lock(mutex);
        return store != nullptr && !store_lifetime.expired();
    }

    // Whether a new edit may not start: the port or its editor went away.
    bool refuses() const {
        std::lock_guard lock(mutex);
        return closed || refused || !connected();
    }

    // Take one gesture lease off the ledger. Nothing once disconnected: then
    // disconnect() ends them.
    std::optional<state::ParamID> take_held() {
        std::lock_guard lock(mutex);
        if (!connected() || held.empty())
            return std::nullopt;
        const auto first = held.begin();
        const state::ParamID id = first->first;
        if (--first->second == 0)
            held.erase(first);
        return id;
    }

    bool known(state::ParamID id) const {
        return std::any_of(infos.begin(), infos.end(),
                           [id](const state::ParamInfo& p) { return p.id == id; });
    }
};

StateStoreParamPort::StateStoreParamPort(state::StateStore& store)
    : link_(std::make_shared<Link>()) {
    link_->store = &store;
    link_->store_lifetime = store.lifetime();
    const auto all = store.all_params();
    link_->infos.assign(all.begin(), all.end());
    const auto groups = store.all_groups();
    link_->groups.assign(groups.begin(), groups.end());
}

StateStoreParamPort::~StateStoreParamPort() {
    {
        std::lock_guard lock(link_->mutex);
        link_->closed = true;
    }
    release_all();
}

std::span<const state::ParamInfo> StateStoreParamPort::params() const {
    return link_->infos;
}

std::span<const state::ParamGroup> ParamPort::groups() const {
    return {};
}

std::span<const state::ParamGroup> StateStoreParamPort::groups() const {
    return link_->groups;
}

const state::ParamInfo* StateStoreParamPort::info(state::ParamID id) const {
    for (const auto& p : link_->infos)
        if (p.id == id)
            return &p;
    return nullptr;
}

float StateStoreParamPort::get(state::ParamID id) const {
    float value = 0.0f;
    const auto link = link_;
    link->with_store([&](state::StateStore& store) { value = store.get_value(id); });
    return value;
}

void StateStoreParamPort::begin(state::ParamID id) {
    const auto link = link_;
    if (!link->known(id) || link->refuses())
        return;
    link->with_store([&](state::StateStore& store) {
        // The store counts leases across every port and binding on this
        // store, so the host sees one begin for overlapping gestures; this
        // port counts its own share so it can close exactly what it opened.
        // An end that is still queued goes to the host first. If the host
        // closes the editor there, nothing may begin any more. The gesture is
        // counted before its own begin: a host that closes the editor in that
        // callback then finds the gesture and ends it.
        store.flush_deferred_gesture_release(id);
        {
            std::lock_guard lock(link->mutex);
            if (link->refuses())
                return;
            ++link->held[id];
        }
        store.acquire_gesture(id);
    });
}

void StateStoreParamPort::set(state::ParamID id, float plain_value) {
    const auto link = link_;
    if (!link->known(id) || link->refuses())
        return;
    const bool in_gesture = open_gestures(id) > 0;
    link->with_store([&](state::StateStore& store) {
        if (in_gesture) {
            store.set_value(id, plain_value);
            return;
        }
        // As in begin(): the host may close the editor in a queued end.
        store.flush_deferred_gesture_release(id);
        if (link->refuses())
            return;
        // A write outside a gesture is a complete edit. Hosts expect every
        // editor value change inside a begin/end bracket (VST3 performEdit is
        // only valid between beginEdit and endEdit), so bracket it here.
        if (store.gesture_open(id)) {
            // Another editor's gesture is open; the write is its value.
            store.acquire_gesture(id);
            if (!link->connected())
                return;
            store.set_value(id, plain_value);
            if (link->connected())
                store.release_gesture(id);
            return;
        }
        // The format's echo guard decides at the bracket's begin whether this
        // write mirrors a value the host just wrote (a script reacting to
        // playback or a preset). If so, the bracket is closed unreported and
        // the write is made bare, as the default editor makes it, so the
        // guard hides it like any other echo. An earlier gesture's queued end,
        // flushed above before this begin, reaches the guard
        // while nothing is decided and is reported as it always was.
        bool echo = false;
        {
            ScopedOneShotParameterEdit one_shot(id);
            store.acquire_gesture(id);
            if (!link->connected())
                return;
            echo = one_shot.echo();
            if (echo)
                store.release_gesture(id);
        }
        store.set_value(id, plain_value);
        if (!echo && link->connected())
            store.release_gesture(id);
    });
}

void StateStoreParamPort::end(state::ParamID id) {
    const auto link = link_;
    {
        std::lock_guard lock(link->mutex);
        const auto found = link->held.find(id);
        if (found == link->held.end())
            return;
        if (--found->second == 0)
            link->held.erase(found);
    }
    link->with_store([&](state::StateStore& store) { store.release_gesture(id); });
}

ParamSubscription StateStoreParamPort::add_listener(Listener listener) {
    std::shared_ptr<Registration> registration;
    const auto link = link_;
    const bool connected = link->with_store([&](state::StateStore& store) {
        // Main-thread delivery coalesces audio-thread writes to their latest
        // value; Reconcile replays the current value after a state restore so
        // an editor's cached control positions follow the restored state.
        registration = std::make_shared<Registration>(
            store.add_listener(std::move(listener), state::ListenerThread::Main,
                               state::ListenerRestoreBehavior::Reconcile));
    });
    if (!connected || !registration)
        return {};
    {
        std::lock_guard lock(link->mutex);
        link->tokens.push_back(registration);
    }
    std::weak_ptr<Link> weak = link;
    // A token holds its store's listener registry weakly, so resetting it is
    // safe after the store is gone. disconnect() may be resetting the same
    // registration on another thread; reset_once() lets only one of them.
    return ParamSubscription([weak, registration] {
        if (auto link = weak.lock()) {
            std::lock_guard lock(link->mutex);
            auto& tokens = link->tokens;
            tokens.erase(std::remove(tokens.begin(), tokens.end(), registration), tokens.end());
        }
        registration->reset_once();
    });
}

void StateStoreParamPort::release_all() {
    const auto link = link_;
    link->with_store([&](state::StateStore& store) {
        // One at a time: if the host disconnects the port in an end callback,
        // disconnect() finds the rest here and ends them.
        while (const auto id = link->take_held())
            store.release_gesture(*id);
    });
}

void StateStoreParamPort::refuse_edits(bool refused) {
    std::lock_guard lock(link_->mutex);
    link_->refused = refused;
}

void StateStoreParamPort::disconnect() {
    state::StateStore* store = nullptr;
    std::unordered_map<state::ParamID, int> ledger;
    std::vector<std::shared_ptr<Registration>> tokens;
    // A host may destroy the plug-in in the callback of a store call this
    // thread is making. That call does not touch the store once its callback
    // has returned (`Link::connected()`), and waiting for it would never end.
    const auto link = link_;
    const int own_calls = PortStoreCall::running_on(link.get());
    {
        std::unique_lock lock(link->mutex);
        store = std::exchange(link->store, nullptr);
        // No new store call can start; let the ones already inside finish,
        // so nothing touches the store once this returns. This wait is a
        // known, accepted risk: it can only hang a host that disposes off the
        // main thread while holding a lock its own main-thread parameter
        // callback needs. Not waiting (or waiting with a bound) would instead
        // let a gesture call into the departing instance run after it is gone.
        const auto idle = [&] { return link->users == own_calls; };
        if (!link->idle.wait_for(lock, std::chrono::seconds(1), idle)) {
            static std::atomic<bool> reported{false};
            if (!reported.exchange(true))
                runtime::log_error("editor host: disconnecting an editor's port is waiting for a "
                                   "parameter call still running on another thread; a host that "
                                   "holds a lock that call needs while it disposes of the plug-in "
                                   "will hang here");
            link->idle.wait(lock, idle);
        }
        ledger = std::move(link->held);
        link->held.clear();
        tokens = std::move(link->tokens);
        link->tokens.clear();
    }
    if (store == nullptr || link->store_lifetime.expired())
        return;
    // The host may destroy the plug-in, and with it the store, in an end
    // callback.
    const auto alive = store->lifetime();
    for (const auto& [id, count] : ledger)
        for (int i = 0; i < count && !alive.expired(); ++i)
            store->release_gesture(id);
    for (auto& registration : tokens)
        registration->reset_once();
}

bool StateStoreParamPort::connected() const {
    return link_->connected();
}

int StateStoreParamPort::open_gestures(state::ParamID id) const {
    std::lock_guard lock(link_->mutex);
    const auto found = link_->held.find(id);
    return found == link_->held.end() ? 0 : found->second;
}

} // namespace pulp::format
