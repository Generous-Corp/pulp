#include <pulp/audio/audio_focus.hpp>

namespace pulp::audio {

// ── Token ──────────────────────────────────────────────────────────────────

void AudioFocusRegistry::Token::reset() noexcept {
    if (id_ != 0) {
        if (state_ != nullptr)
            state_->active.store(false, std::memory_order_release);
        AudioFocusRegistry::instance().unsubscribe(id_);
        id_ = 0;
        state_.reset();
    }
}

// ── Registry ───────────────────────────────────────────────────────────────

AudioFocusRegistry& AudioFocusRegistry::instance() {
    static AudioFocusRegistry reg;
    return reg;
}

AudioFocusRegistry::Token AudioFocusRegistry::subscribe(Callback cb) {
    if (!cb) return Token{};

    std::lock_guard<std::mutex> lock(mtx_);
    int id = next_id_++;
    auto state = std::make_shared<Token::State>();
    cbs_.push_back(Entry{id, state, std::move(cb)});
    return Token{id, std::move(state)};
}

void AudioFocusRegistry::unsubscribe(int id) noexcept {
    std::lock_guard<std::mutex> lock(mtx_);
    for (auto it = cbs_.begin(); it != cbs_.end(); ++it) {
        if (it->id == id) {
            cbs_.erase(it);
            return;
        }
    }
}

void AudioFocusRegistry::publish(AudioFocusState state) {
    current_.store(static_cast<std::uint8_t>(state), std::memory_order_release);

    // Copy the callback list under the lock so we can dispatch outside
    // it. A callback that drops its own token (and re-enters
    // unsubscribe) would otherwise deadlock on mtx_. Snapshot cost is
    // O(subscribers) but the number is tiny in practice (one per
    // audio stream + one or two tools).
    std::vector<Entry> snapshot;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        snapshot = cbs_;
    }
    for (auto& entry : snapshot) {
        if (entry.state->active.load(std::memory_order_acquire) && entry.callback)
            entry.callback(state);
    }
}

void AudioFocusRegistry::reset_for_test() {
    std::lock_guard<std::mutex> lock(mtx_);
    for (const auto& entry : cbs_)
        entry.state->active.store(false, std::memory_order_release);
    cbs_.clear();
    current_.store(static_cast<std::uint8_t>(AudioFocusState::gained),
                   std::memory_order_release);
}

} // namespace pulp::audio
