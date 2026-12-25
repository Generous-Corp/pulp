#include <pulp/view/frame_clock.hpp>
#include <algorithm>

namespace pulp::view {

bool FrameClock::tick(float dt) {
    const auto alive = liveness_token();
    const auto pass = ended_passes_;
    if (dt < 0) dt = 0;
    dt_ = dt;
    time_ += dt;
    ++frame_;

    const auto count = subscribers_.size();

    for (std::size_t i = 0; i < count && i < subscribers_.size(); ++i) {
        if (!subscribers_[i].active) {
            continue;
        }

        const int id = subscribers_[i].id;
        auto callback = subscribers_[i].callback;
        const bool keep = callback(dt);
        if (alive.expired())
            return false;

        auto it = std::find_if(subscribers_.begin(), subscribers_.end(),
            [id](const Subscriber& s) { return s.id == id; });
        if (it != subscribers_.end() && !keep) {
            it->active = false;
        }
        if (ended_passes_ != pass)
            return false;
    }

    // Compact dead subscribers
    subscribers_.erase(
        std::remove_if(subscribers_.begin(), subscribers_.end(),
            [](const Subscriber& s) { return !s.active; }),
        subscribers_.end());
    return true;
}

int FrameClock::subscribe(std::function<bool(float dt)> callback) {
    int id = next_id_++;
    subscribers_.push_back({id, std::move(callback), true});
    return id;
}

void FrameClock::unsubscribe(int id) {
    for (auto& sub : subscribers_) {
        if (sub.id == id) {
            sub.active = false;
            break;
        }
    }
}

bool FrameClock::has_active_subscribers() const {
    for (auto& sub : subscribers_) {
        if (sub.active) return true;
    }
    return false;
}

int FrameClock::subscribe_activity(std::function<void(float dt)> callback) {
    int id = next_id_++;
    activity_subscribers_.push_back({id, std::move(callback), true});
    return id;
}

void FrameClock::unsubscribe_activity(int id) {
    for (auto& sub : activity_subscribers_) {
        if (sub.id == id) {
            sub.active = false;
            break;
        }
    }
}

bool FrameClock::has_activity_subscribers() const {
    for (auto& sub : activity_subscribers_) {
        if (sub.active) return true;
    }
    return false;
}

bool FrameClock::pump_activity(float dt) {
    const auto alive = liveness_token();
    const auto pass = ended_passes_;
    if (dt < 0) dt = 0;

    // Re-entrancy-safe like tick(): snapshot the count, re-find by id (a callback
    // may (un)subscribe an activity probe or flip a liveness flag), then compact.
    const auto count = activity_subscribers_.size();
    for (std::size_t i = 0; i < count && i < activity_subscribers_.size(); ++i) {
        if (!activity_subscribers_[i].active) continue;
        const int id = activity_subscribers_[i].id;
        auto callback = activity_subscribers_[i].callback;
        callback(dt);
        if (alive.expired() || ended_passes_ != pass)
            return false;
        // The callback may have marked this id inactive; nothing else to do.
        (void)id;
    }

    activity_subscribers_.erase(
        std::remove_if(activity_subscribers_.begin(), activity_subscribers_.end(),
            [](const ActivitySubscriber& s) { return !s.active; }),
        activity_subscribers_.end());
    return true;
}

void FrameClock::reset() {
    subscribers_.clear();
    activity_subscribers_.clear();
    time_ = 0;
    dt_ = 0;
    frame_ = 0;
    next_id_ = 1;
}

} // namespace pulp::view
