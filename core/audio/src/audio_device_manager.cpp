/// @file audio_device_manager.cpp
/// AudioDeviceManager — persistent device state plus the audio/MIDI lifecycle
/// and hotplug recovery hub.

#include <pulp/audio/audio_device_manager.hpp>
#include <pulp/state/properties_file.hpp>

#include <algorithm>
#include <bitset>
#include <unordered_set>
#include <utility>

namespace pulp::audio {

namespace {

int popcount64(uint64_t v) noexcept {
    return static_cast<int>(std::bitset<64>(v).count());
}

}  // namespace

// ── MidiSubscriptionToken ───────────────────────────────────────────

MidiSubscriptionToken::MidiSubscriptionToken(MidiSubscriptionToken&& other) noexcept
    : manager_(std::move(other.manager_)),
      manager_raw_(other.manager_raw_),
      id_(other.id_) {
    other.manager_raw_ = nullptr;
    other.id_ = 0;
}

MidiSubscriptionToken& MidiSubscriptionToken::operator=(MidiSubscriptionToken&& other) noexcept {
    if (this != &other) {
        reset();
        manager_     = std::move(other.manager_);
        manager_raw_ = other.manager_raw_;
        id_          = other.id_;
        other.manager_raw_ = nullptr;
        other.id_          = 0;
    }
    return *this;
}

MidiSubscriptionToken::~MidiSubscriptionToken() {
    reset();
}

void MidiSubscriptionToken::reset() noexcept {
    if (id_ == 0) return;
    if (auto pegged = manager_.lock()) {
        // Manager still alive — pegged keeps it alive until we return.
        if (manager_raw_) {
            manager_raw_->unsubscribe_midi(id_);
        }
    }
    manager_.reset();
    manager_raw_ = nullptr;
    id_ = 0;
}

// ── AudioDeviceManager ──────────────────────────────────────────────

// DispatchGuard: RAII ref-count that increments `in_flight_` on
// construction (unless the manager is already closed) and decrements
// + notifies `latch_close()` on destruction. Single-purpose helper —
// defined inline here at the top of the TU so every dispatcher in the
// file can construct one on the stack.
class AudioDeviceManager::DispatchGuard {
public:
    explicit DispatchGuard(AudioDeviceManager* mgr) : mgr_(mgr) {
        std::lock_guard<std::mutex> lk(mgr_->latch_mu_);
        if (mgr_->closed_.load(std::memory_order_acquire)) {
            entered_ = false;  // closed; dispatchers bail on entered() == false.
            return;
        }
        ++mgr_->in_flight_;
        entered_ = true;
    }
    ~DispatchGuard() {
        if (!entered_) return;
        std::lock_guard<std::mutex> lk(mgr_->latch_mu_);
        if (--mgr_->in_flight_ == 0) {
            mgr_->latch_cv_.notify_all();
        }
    }
    bool entered() const noexcept { return entered_; }
    DispatchGuard(const DispatchGuard&) = delete;
    DispatchGuard& operator=(const DispatchGuard&) = delete;
private:
    AudioDeviceManager* mgr_;
    bool entered_ = false;
};

struct AudioDeviceManager::MidiPortLink {
    std::recursive_mutex mu; // recursive: a subscriber may detach from inside a refresh
    AudioDeviceManager* manager = nullptr;
};

struct AudioDeviceManager::AudioSystemLink {
    std::recursive_mutex mu;
    AudioDeviceManager* manager = nullptr;
    AudioSystem* system = nullptr;
};

AudioDeviceManager::AudioDeviceManager()
    : lifetime_(std::make_shared<int>(0)) {
}

AudioDeviceManager::~AudioDeviceManager() {
    // Latch the manager first so any in-flight dispatcher returns
    // before we tear state down. After latch_close(), subsequent
    // dispatches are no-ops, and `in_flight_` is guaranteed zero.
    latch_close();

    // Stop MIDI input before anything the callbacks reach is torn down.
    // Dispatches already no-op after the latch; closing waits for any
    // callback still running inside a device.
    {
        pulp::midi::MidiSystem* system = nullptr;
        bool installed = false;
        std::shared_ptr<MidiPortLink> link;
        {
            std::lock_guard<std::mutex> lk(input_mu_);
            link = std::move(midi_link_);
            system = midi_system_;
            installed = midi_port_callback_installed_;
            midi_system_ = nullptr;
            midi_port_callback_installed_ = false;
            settings_ = nullptr;
        }
        if (system && installed)
            system->set_port_change_callback(nullptr);
        // A callback the system already copied may still arrive. Cutting the
        // link waits for one that is running and turns later ones into no-ops.
        if (link) {
            std::lock_guard<std::recursive_mutex> lk(link->mu);
            link->manager = nullptr;
        }
        std::vector<EnabledInput> inputs;
        {
            std::lock_guard<std::mutex> lk(input_mu_);
            inputs.swap(enabled_inputs_);
        }
        for (auto& in : inputs) {
            if (in.device)
                in.device->close();
        }
    }

    // Detach from any bound AudioSystem so its callback can no longer
    // reach us. Equivalent to attach_audio_system(nullptr) without
    // the dispatch indirection.
    auto link = std::move(audio_system_link_);
    if (attached_system_)
        attached_system_->set_device_change_callback(nullptr);
    attached_system_ = nullptr;
    if (link) {
        std::lock_guard<std::recursive_mutex> lk(link->mu);
        link->manager = nullptr;
        link->system = nullptr;
    }

    // Drop lifetime_ so any outstanding tokens that observe via
    // weak_ptr.lock() see the manager as already dead and skip the
    // unsubscribe call. The token destructor is then a safe no-op.
    lifetime_.reset();

    {
        std::lock_guard<std::mutex> lk(midi_mu_);
        midi_subs_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(device_change_mu_);
        device_change_subs_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(midi_ep_mu_);
        midi_ep_subs_.clear();
    }
}

// ── Persistence ─────────────────────────────────────────────────────

std::optional<DeviceSelection> AudioDeviceManager::load_selection(
    const pulp::state::ApplicationProperties& props) {
    const auto& user = props.user_settings();

    const bool any_present =
        user.contains(adm_keys::kOutputDevice) ||
        user.contains(adm_keys::kInputDevice)  ||
        user.contains(adm_keys::kSampleRate)   ||
        user.contains(adm_keys::kBufferSize)   ||
        user.contains(adm_keys::kOutputChannelMask) ||
        user.contains(adm_keys::kInputChannelMask);
    if (!any_present) return std::nullopt;

    DeviceSelection sel;
    if (auto v = user.get_string(adm_keys::kOutputDevice))      sel.output_device = *v;
    if (auto v = user.get_string(adm_keys::kInputDevice))       sel.input_device  = *v;
    if (auto v = user.get_double(adm_keys::kSampleRate))        sel.sample_rate   = *v;
    if (auto v = user.get_int   (adm_keys::kBufferSize))        sel.buffer_size   = static_cast<int>(*v);
    if (auto v = user.get_int   (adm_keys::kOutputChannelMask)) sel.output_channel_mask = static_cast<uint64_t>(*v);
    if (auto v = user.get_int   (adm_keys::kInputChannelMask))  sel.input_channel_mask  = static_cast<uint64_t>(*v);
    return sel;
}

bool AudioDeviceManager::save_selection(pulp::state::ApplicationProperties& props,
                                        const DeviceSelection& sel) {
    auto& user = props.user_settings();
    user.set_string(adm_keys::kOutputDevice,      sel.output_device);
    user.set_string(adm_keys::kInputDevice,       sel.input_device);
    user.set_double(adm_keys::kSampleRate,        sel.sample_rate);
    user.set_int   (adm_keys::kBufferSize,        sel.buffer_size);
    user.set_int   (adm_keys::kOutputChannelMask, static_cast<int64_t>(sel.output_channel_mask));
    user.set_int   (adm_keys::kInputChannelMask,  static_cast<int64_t>(sel.input_channel_mask));
    // PropertiesFile::save() requires a path. If the caller never
    // load()ed (so path_ is empty), point it at the platform-standard
    // location `user_settings_dir(app_name)/settings.json` so the
    // first save() succeeds without round-tripping through
    // ApplicationProperties::save() (which is void).
    if (user.path().empty()) {
        const std::string dir = pulp::state::ApplicationProperties::user_settings_dir(props.app_name());
        return user.save(dir + "/settings.json");
    }
    return user.save();
}

AudioDeviceManager::ResolveResult AudioDeviceManager::resolve_selection(
    const DeviceSelection& sel,
    const std::vector<DeviceInfo>& available,
    const std::string& fallback_output_id,
    const std::string& fallback_input_id) {
    auto present = [&](const std::string& id) {
        if (id.empty()) return false;
        for (const auto& d : available) {
            if (d.id == id) return true;
        }
        return false;
    };

    ResolveResult r{sel, false, false};
    if (!present(sel.output_device)) {
        r.resolved.output_device = fallback_output_id;
        r.fallback_used_output = true;
    }
    if (!present(sel.input_device)) {
        // Empty input is valid (output-only host); only flag a fallback
        // when the persisted id was non-empty but missing.
        if (!sel.input_device.empty()) r.fallback_used_input = true;
        r.resolved.input_device = fallback_input_id;
        // If both persisted and fallback are empty, no fallback occurred.
        if (sel.input_device.empty() && fallback_input_id.empty()) {
            r.fallback_used_input = false;
        }
    }
    return r;
}

DeviceConfig AudioDeviceManager::selection_to_config(
    const DeviceSelection& sel,
    int default_output_channels,
    int default_input_channels) {
    DeviceConfig cfg;
    cfg.device_id   = sel.output_device;
    cfg.sample_rate = sel.sample_rate > 0.0 ? sel.sample_rate : 48000.0;
    cfg.buffer_size = sel.buffer_size > 0   ? sel.buffer_size : 256;
    cfg.output_channels = sel.output_channel_mask != 0
        ? popcount64(sel.output_channel_mask)
        : default_output_channels;
    cfg.input_channels = sel.input_channel_mask != 0
        ? popcount64(sel.input_channel_mask)
        : default_input_channels;
    return cfg;
}

// ── MIDI hub ────────────────────────────────────────────────────────

MidiSubscriptionToken AudioDeviceManager::subscribe_midi(MidiHandler handler) {
    if (!handler) return {};
    // Allocate the id BEFORE taking midi_mu_. Token ids are globally
    // unique across every subscription map on this manager — see the
    // comment on next_token_id_ in the header. Doing it outside the
    // lock keeps the critical section minimal and means a hypothetical
    // future reordering of subscribe calls can never reuse an id.
    const uint64_t id = next_token_id_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(midi_mu_);
    midi_subs_.emplace(id, std::move(handler));
    return MidiSubscriptionToken(
        std::weak_ptr<void>(lifetime_),
        this,
        id);
}

void AudioDeviceManager::dispatch_midi_event(const pulp::midi::MidiEvent& event) {
    // After latch_close() this returns immediately, so a host can
    // safely destroy subscribers' owning objects once the latch
    // returns.
    DispatchGuard guard(this);
    if (!guard.entered()) return;

    // Snapshot under lock so a subscriber callback that itself
    // (un)subscribes doesn't iterate-while-mutating. Copy is cheap —
    // std::function holds a small handler, and the subscriber count
    // for a host is typically O(few).
    std::vector<MidiHandler> handlers;
    {
        std::lock_guard<std::mutex> lk(midi_mu_);
        handlers.reserve(midi_subs_.size());
        for (auto& [_id, fn] : midi_subs_) handlers.push_back(fn);
    }
    for (auto& fn : handlers) {
        if (fn) fn(event);
    }
}

std::size_t AudioDeviceManager::midi_subscriber_count() const {
    std::lock_guard<std::mutex> lk(midi_mu_);
    return midi_subs_.size();
}

void AudioDeviceManager::unsubscribe_midi(uint64_t id) noexcept {
    // Token destructors call this for both MIDI-event and MIDI-endpoint
    // subscriptions (they share the MidiSubscriptionToken type for
    // brevity). Try both maps — erase() of a missing key is a no-op.
    {
        std::lock_guard<std::mutex> lk(midi_mu_);
        if (midi_subs_.erase(id) != 0) return;
    }
    {
        std::lock_guard<std::mutex> lk(midi_ep_mu_);
        midi_ep_subs_.erase(id);
    }
}

// ── CPU load ────────────────────────────────────────────────────────

void AudioDeviceManager::begin_cpu_measure(int num_frames, float sample_rate) {
    load_.begin(num_frames, sample_rate);
}

void AudioDeviceManager::end_cpu_measure() {
    load_.end();
}

float AudioDeviceManager::cpu_load() const {
    return load_.load();
}

float AudioDeviceManager::peak_cpu_load() const {
    return load_.peak_load();
}

AudioProcessLoadSnapshot AudioDeviceManager::process_load_snapshot() const {
    return load_.snapshot();
}

void AudioDeviceManager::reset_peak_cpu_load() {
    load_.reset_peak();
}

AudioDeviceManager::RuntimeTelemetrySnapshot
AudioDeviceManager::runtime_telemetry_snapshot() const {
    return RuntimeTelemetrySnapshot{
        .process_load = load_.snapshot(),
        .xrun_count = xrun_count(),
    };
}

// ── Lifecycle / hotplug / recovery ──────────────────────────────────

// ── DeviceChangeToken ───────────────────────────────────────────────

AudioDeviceManager::DeviceChangeToken::DeviceChangeToken(
    DeviceChangeToken&& other) noexcept
    : manager_(std::move(other.manager_)),
      manager_raw_(other.manager_raw_),
      id_(other.id_) {
    other.manager_raw_ = nullptr;
    other.id_ = 0;
}

AudioDeviceManager::DeviceChangeToken&
AudioDeviceManager::DeviceChangeToken::operator=(
    DeviceChangeToken&& other) noexcept {
    if (this != &other) {
        reset();
        manager_     = std::move(other.manager_);
        manager_raw_ = other.manager_raw_;
        id_          = other.id_;
        other.manager_raw_ = nullptr;
        other.id_          = 0;
    }
    return *this;
}

AudioDeviceManager::DeviceChangeToken::~DeviceChangeToken() {
    reset();
}

void AudioDeviceManager::DeviceChangeToken::reset() noexcept {
    if (id_ == 0) return;
    if (auto pegged = manager_.lock()) {
        if (manager_raw_) {
            manager_raw_->unsubscribe_device_change(id_);
        }
    }
    manager_.reset();
    manager_raw_ = nullptr;
    id_ = 0;
}

// ── Hotplug / device change ─────────────────────────────────────────

AudioDeviceManager::DeviceChangeToken
AudioDeviceManager::subscribe_device_changes(DeviceChangeHandler handler) {
    if (!handler) return {};
    // Shared counter — see next_token_id_ comment in the header.
    // DeviceChangeToken routes to its own unsubscribe path, so this
    // particular allocation can't currently collide with MIDI, but
    // using the shared counter guarantees future-proofing if any
    // unsubscribe path ever probes additional maps.
    const uint64_t id = next_token_id_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(device_change_mu_);
    device_change_subs_.emplace(id, std::move(handler));
    return DeviceChangeToken(
        std::weak_ptr<void>(lifetime_),
        this,
        id);
}

std::size_t AudioDeviceManager::device_change_subscriber_count() const {
    std::lock_guard<std::mutex> lk(device_change_mu_);
    return device_change_subs_.size();
}

void AudioDeviceManager::unsubscribe_device_change(uint64_t id) noexcept {
    std::lock_guard<std::mutex> lk(device_change_mu_);
    device_change_subs_.erase(id);
}

void AudioDeviceManager::attach_audio_system(AudioSystem* system) {
    // If we were already bound, clear the old callback so the previous
    // AudioSystem stops talking to us.
    if (attached_system_ && attached_system_ != system) {
        attached_system_->set_device_change_callback(nullptr);
    }
    if (audio_system_link_) {
        std::lock_guard<std::recursive_mutex> lk(audio_system_link_->mu);
        audio_system_link_->manager = nullptr;
        audio_system_link_->system = nullptr;
        audio_system_link_.reset();
    }
    attached_system_ = system;
    if (!system) return;

    auto link = std::make_shared<AudioSystemLink>();
    link->manager = this;
    link->system = system;
    audio_system_link_ = link;

    // Bridge the AudioSystem's "the list changed" callback into a
    // structured DeviceChangeEvent the manager can fan out. We can't
    // know "what" changed from the CoreAudio side without diffing
    // (which is the subscriber's job if they care), so the kind is
    // `Unknown` here.
    system->set_device_change_callback([link]() {
        std::lock_guard<std::recursive_mutex> lk(link->mu);
        if (!link->manager || !link->system)
            return;
        DeviceChangeEvent ev;
        ev.kind    = DeviceChangeKind::Unknown;
        ev.devices = link->system->enumerate_devices();
        link->manager->dispatch_device_change(ev);
    });
}

void AudioDeviceManager::dispatch_device_change(const DeviceChangeEvent& event) {
    DispatchGuard guard(this);
    if (!guard.entered()) return;  // closed; drop event.

    std::vector<DeviceChangeHandler> handlers;
    {
        std::lock_guard<std::mutex> lk(device_change_mu_);
        handlers.reserve(device_change_subs_.size());
        for (auto& [_id, fn] : device_change_subs_) handlers.push_back(fn);
    }
    for (auto& fn : handlers) {
        if (fn) fn(event);
    }
}

// ── Default-device change ───────────────────────────────────────────

void AudioDeviceManager::set_default_device_change_handler(
    DefaultDeviceChangeHandler handler) {
    std::lock_guard<std::mutex> lk(default_dev_mu_);
    default_dev_handler_ = std::move(handler);
}

void AudioDeviceManager::dispatch_default_device_change(
    bool is_input, const std::string& new_device_id) {
    DispatchGuard guard(this);
    if (!guard.entered()) return;

    DefaultDeviceChangeHandler handler;
    {
        std::lock_guard<std::mutex> lk(default_dev_mu_);
        handler = default_dev_handler_;
    }
    if (handler) handler(is_input, new_device_id);
}

// ── Sample-rate change ──────────────────────────────────────────────

void AudioDeviceManager::set_sample_rate_change_handler(
    SampleRateChangeHandler handler) {
    std::lock_guard<std::mutex> lk(sr_mu_);
    sr_handler_ = std::move(handler);
}

void AudioDeviceManager::dispatch_sample_rate_change(double new_rate) {
    DispatchGuard guard(this);
    if (!guard.entered()) return;

    last_sr_.store(new_rate, std::memory_order_relaxed);
    sr_change_count_.fetch_add(1, std::memory_order_relaxed);

    SampleRateChangeHandler handler;
    {
        std::lock_guard<std::mutex> lk(sr_mu_);
        handler = sr_handler_;
    }
    if (handler) handler(new_rate);
}

std::uint64_t AudioDeviceManager::sample_rate_change_count() const {
    return sr_change_count_.load(std::memory_order_relaxed);
}

double AudioDeviceManager::last_sample_rate() const {
    return last_sr_.load(std::memory_order_relaxed);
}

// ── xrun tracking ───────────────────────────────────────────────────

void AudioDeviceManager::bump_xrun_counter(std::uint64_t delta) {
    xrun_counter_.fetch_add(delta, std::memory_order_relaxed);
}

std::uint64_t AudioDeviceManager::xrun_count() const {
    return xrun_counter_.load(std::memory_order_relaxed);
}

void AudioDeviceManager::reset_xrun_counter() {
    xrun_counter_.store(0, std::memory_order_relaxed);
}

// ── MIDI endpoint tracking ──────────────────────────────────────────

MidiSubscriptionToken AudioDeviceManager::subscribe_midi_endpoints(
    MidiEndpointChangeHandler handler) {
    if (!handler) return {};
    // Globally unique across midi_subs_ AND midi_ep_subs_; see
    // next_token_id_ comment in the header. This is what stops
    // unsubscribe_midi() from erasing the wrong subscriber when a
    // MIDI handler and an endpoint handler happen to share an id
    // (previously both counters started at 1).
    const uint64_t id = next_token_id_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(midi_ep_mu_);
    midi_ep_subs_.emplace(id, std::move(handler));
    // Reuse MidiSubscriptionToken; its unsubscribe routes via
    // unsubscribe_midi_endpoint() because we mark the id with the
    // bit-31 channel — but that pattern bloats the token surface for
    // little gain. Instead, both unsubscribe paths run a quick erase()
    // on both maps with their respective mutexes. erase() of a missing
    // key is a no-op, so a token from subscribe_midi_endpoints() that
    // gets routed to unsubscribe_midi() is harmless: the wrong map is
    // checked, erase returns 0, lookup of the right map happens next
    // call. To keep semantics clear, we make the token always call
    // unsubscribe_midi(), and unsubscribe_midi() tries both maps.
    return MidiSubscriptionToken(
        std::weak_ptr<void>(lifetime_),
        this,
        id);
}

std::size_t AudioDeviceManager::midi_endpoint_subscriber_count() const {
    std::lock_guard<std::mutex> lk(midi_ep_mu_);
    return midi_ep_subs_.size();
}

void AudioDeviceManager::unsubscribe_midi_endpoint(uint64_t id) noexcept {
    std::lock_guard<std::mutex> lk(midi_ep_mu_);
    midi_ep_subs_.erase(id);
}

void AudioDeviceManager::set_midi_endpoints(std::vector<MidiEndpoint> endpoints) {
    // Compute additions / removals before we publish, then dispatch
    // outside the lock.
    std::vector<MidiEndpointChange> changes;
    {
        std::lock_guard<std::mutex> lk(midi_ep_mu_);

        // Identity is direction plus id: an input and an output may share
        // an id (WinMM numbers each list from zero).
        auto key = [](const MidiEndpoint& ep) {
            return std::string(ep.is_input ? "i:" : "o:") + ep.id;
        };
        std::unordered_set<std::string> old_ids;
        old_ids.reserve(midi_endpoints_.size());
        for (const auto& ep : midi_endpoints_)
            old_ids.insert(key(ep));

        std::unordered_set<std::string> new_ids;
        new_ids.reserve(endpoints.size());
        for (const auto& ep : endpoints)
            new_ids.insert(key(ep));

        // Removals: in old, not in new.
        for (const auto& ep : midi_endpoints_) {
            if (new_ids.find(key(ep)) == new_ids.end()) {
                changes.push_back({MidiEndpointChangeKind::Removed, ep});
            }
        }
        // Additions: in new, not in old.
        for (const auto& ep : endpoints) {
            if (old_ids.find(key(ep)) == old_ids.end()) {
                changes.push_back({MidiEndpointChangeKind::Added, ep});
            }
        }

        midi_endpoints_ = std::move(endpoints);
        endpoints_known_ = true;
    }

    DispatchGuard guard(this);
    if (!guard.entered()) return;

    if (changes.empty()) {
        // No delta, but an enabled input whose last open attempt failed
        // (device busy) gets another try on every refresh.
        reconcile_midi_inputs();
        return;
    }

    std::vector<MidiEndpointChangeHandler> handlers;
    {
        std::lock_guard<std::mutex> lk(midi_ep_mu_);
        handlers.reserve(midi_ep_subs_.size());
        for (auto& [_id, fn] : midi_ep_subs_) handlers.push_back(fn);
    }
    for (auto& fn : handlers) {
        if (!fn) continue;
        for (const auto& change : changes) fn(change);
    }
    reconcile_midi_inputs();
}

std::vector<AudioDeviceManager::MidiEndpoint>
AudioDeviceManager::midi_endpoints() const {
    std::lock_guard<std::mutex> lk(midi_ep_mu_);
    return midi_endpoints_;
}

// ── Enabled MIDI inputs and reconnection ────────────────────────────

void AudioDeviceManager::attach_midi_system(pulp::midi::MidiSystem* system,
                                            bool install_port_change_callback) {
    pulp::midi::MidiSystem* previous = nullptr;
    bool previous_installed = false;
    std::shared_ptr<MidiPortLink> previous_link;
    std::shared_ptr<MidiPortLink> link;
    if (system && install_port_change_callback) {
        link = std::make_shared<MidiPortLink>();
        link->manager = this;
    }
    {
        std::lock_guard<std::mutex> lk(input_mu_);
        previous = midi_system_;
        previous_installed = midi_port_callback_installed_;
        previous_link = std::move(midi_link_);
        midi_system_ = system;
        midi_port_callback_installed_ = system && install_port_change_callback;
        midi_link_ = link;
    }
    if (previous && previous_installed && previous != system) {
        previous->set_port_change_callback(nullptr);
    }
    if (previous_link) {
        std::lock_guard<std::recursive_mutex> lk(previous_link->mu);
        previous_link->manager = nullptr;
    }
    if (!system)
        return;
    if (link) {
        system->set_port_change_callback([link] {
            std::lock_guard<std::recursive_mutex> lk(link->mu);
            if (link->manager)
                link->manager->refresh_midi_endpoints();
        });
    }
    refresh_midi_endpoints();
}

void AudioDeviceManager::refresh_midi_endpoints() {
    DispatchGuard guard(this);
    if (!guard.entered())
        return;

    std::lock_guard<std::recursive_mutex> refresh_lk(refresh_mu_);
    pulp::midi::MidiSystem* system = nullptr;
    {
        std::lock_guard<std::mutex> lk(input_mu_);
        system = midi_system_;
    }
    if (!system)
        return;

    std::vector<MidiEndpoint> endpoints;
    for (auto& p : system->enumerate_inputs()) {
        endpoints.push_back({std::move(p.id), std::move(p.name), true});
    }
    for (auto& p : system->enumerate_outputs()) {
        endpoints.push_back({std::move(p.id), std::move(p.name), false});
    }
    set_midi_endpoints(std::move(endpoints));
}

void AudioDeviceManager::reconcile_midi_inputs() {
    // Presence comes from the endpoint snapshot; copy it before taking
    // input_mu_ so the two mutexes are never nested.
    std::unordered_set<std::string> present_inputs;
    bool known = false;
    {
        std::lock_guard<std::mutex> lk(midi_ep_mu_);
        known = endpoints_known_;
        for (const auto& ep : midi_endpoints_) {
            if (ep.is_input)
                present_inputs.insert(ep.id);
        }
    }

    std::lock_guard<std::mutex> lk(input_mu_);
    if (!midi_system_ || closed_.load(std::memory_order_acquire))
        return;
    for (auto& in : enabled_inputs_) {
        // Before the first snapshot nothing is known, so try to open and let
        // the backend decide.
        const bool present = !known || present_inputs.count(in.id) != 0;
        if (!present) {
            // Release the stale handle: the OS has already dropped the
            // connection, and a reopen needs a fresh one.
            if (in.device) {
                in.device->close();
                in.device.reset();
            }
            continue;
        }
        if (in.device && in.device->is_open())
            continue;

        auto device = midi_system_->create_input();
        if (!device)
            continue;
        const bool opened =
            device->open(in.id, [this](const pulp::midi::MidiEvent& e) { dispatch_midi_event(e); });
        if (opened)
            in.device = std::move(device);
        else
            in.device.reset();
    }
}

bool AudioDeviceManager::set_midi_input_enabled(const std::string& id, bool enabled) {
    if (id.empty() || is_closed())
        return false;

    std::unique_ptr<pulp::midi::MidiInput> to_close;
    std::vector<std::string> snapshot;
    pulp::state::ApplicationProperties* settings = nullptr;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(input_mu_);
        auto it = std::find_if(enabled_inputs_.begin(), enabled_inputs_.end(),
                               [&](const EnabledInput& e) { return e.id == id; });
        if (enabled && it == enabled_inputs_.end()) {
            enabled_inputs_.push_back({id, nullptr});
            changed = true;
        } else if (!enabled && it != enabled_inputs_.end()) {
            to_close = std::move(it->device);
            enabled_inputs_.erase(it);
            changed = true;
        }
        for (const auto& e : enabled_inputs_)
            snapshot.push_back(e.id);
        settings = settings_;
    }
    if (to_close)
        to_close->close();
    if (changed && settings)
        save_enabled_midi_inputs(*settings, snapshot);

    if (!enabled)
        return false;
    DispatchGuard guard(this);
    if (guard.entered())
        reconcile_midi_inputs();
    return is_midi_input_open(id);
}

bool AudioDeviceManager::is_midi_input_enabled(const std::string& id) const {
    std::lock_guard<std::mutex> lk(input_mu_);
    return std::any_of(enabled_inputs_.begin(), enabled_inputs_.end(),
                       [&](const EnabledInput& e) { return e.id == id; });
}

bool AudioDeviceManager::is_midi_input_open(const std::string& id) const {
    std::lock_guard<std::mutex> lk(input_mu_);
    for (const auto& e : enabled_inputs_) {
        if (e.id == id)
            return e.device && e.device->is_open();
    }
    return false;
}

std::vector<std::string> AudioDeviceManager::enabled_midi_inputs() const {
    std::lock_guard<std::mutex> lk(input_mu_);
    std::vector<std::string> ids;
    ids.reserve(enabled_inputs_.size());
    for (const auto& e : enabled_inputs_)
        ids.push_back(e.id);
    return ids;
}

void AudioDeviceManager::bind_settings(pulp::state::ApplicationProperties* props) {
    std::vector<std::string> saved;
    if (props)
        saved = load_enabled_midi_inputs(*props);
    {
        std::lock_guard<std::mutex> lk(input_mu_);
        settings_ = props;
        for (const auto& id : saved) {
            const bool known = std::any_of(enabled_inputs_.begin(), enabled_inputs_.end(),
                                           [&](const EnabledInput& e) { return e.id == id; });
            if (!known)
                enabled_inputs_.push_back({id, nullptr});
        }
    }
    DispatchGuard guard(this);
    if (guard.entered())
        reconcile_midi_inputs();
}

std::vector<std::string>
AudioDeviceManager::load_enabled_midi_inputs(const pulp::state::ApplicationProperties& props) {
    std::vector<std::string> ids;
    const auto value = props.user_settings().get_string(adm_keys::kEnabledMidiInputs);
    if (!value)
        return ids;
    std::size_t start = 0;
    while (start <= value->size()) {
        const auto end = value->find('\n', start);
        const auto len = (end == std::string::npos ? value->size() : end) - start;
        if (len > 0) {
            auto id = value->substr(start, len);
            if (std::find(ids.begin(), ids.end(), id) == ids.end())
                ids.push_back(std::move(id));
        }
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return ids;
}

bool AudioDeviceManager::save_enabled_midi_inputs(pulp::state::ApplicationProperties& props,
                                                  const std::vector<std::string>& ids) {
    auto& user = props.user_settings();
    if (ids.empty()) {
        user.remove(adm_keys::kEnabledMidiInputs);
    } else {
        std::string joined;
        for (const auto& id : ids) {
            if (!joined.empty())
                joined += '\n';
            joined += id;
        }
        user.set_string(adm_keys::kEnabledMidiInputs, joined);
    }
    if (user.path().empty()) {
        const std::string dir =
            pulp::state::ApplicationProperties::user_settings_dir(props.app_name());
        return user.save(dir + "/settings.json");
    }
    return user.save();
}

// ── Concurrent-callback shutdown ────────────────────────────────────

void AudioDeviceManager::latch_close() {
    // Mark closed first so any dispatcher that wins the race observes
    // the close before it increments `in_flight_`.
    closed_.store(true, std::memory_order_release);

    std::unique_lock<std::mutex> lk(latch_mu_);
    latch_cv_.wait(lk, [this] { return in_flight_ == 0; });
}

bool AudioDeviceManager::is_closed() const noexcept {
    return closed_.load(std::memory_order_acquire);
}

}  // namespace pulp::audio
