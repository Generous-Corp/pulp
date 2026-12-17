#pragma once

#include "pulp/runtime/interaction_event.hpp"
#include "pulp/runtime/spsc_queue.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace pulp::runtime {

template <std::size_t QueueCapacity = 64, std::size_t MaxObjects = 64>
class InteractionRouter final {
    static_assert(QueueCapacity > 0);
    static_assert(MaxObjects > 0);

  public:
    using Clock = std::uint64_t (*)() noexcept;

    explicit InteractionRouter(std::uint64_t source_timeout_ns = 0, Clock clock = nullptr) noexcept
        : source_timeout_ns_(source_timeout_ns), clock_(clock) {}

    bool publish(const InteractionEvent& event) noexcept {
        typename InteractionTracker<MaxObjects>::Result output;
        const auto verdict = tracker_.submit(event, output);
        if (verdict != InteractionVerdict::accepted)
            return false;
        if (event.provider_time_ns != 0)
            last_event_ns_ = event.provider_time_ns;
        else if (clock_ != nullptr)
            last_event_ns_ = clock_();
        bool delivered = true;
        for (const auto& item : output.events_view()) {
            if (fan_out(item))
                continue;
            delivered = false;
            if (item.phase == InteractionPhase::cancel)
                continue;
            const auto cancelled = tracker_.reset();
            for (const auto& cancel : cancelled.events_view())
                (void)fan_out(cancel);
            // The reset cancelled everything; the rest of this batch is stale.
            break;
        }
        return delivered;
    }

    bool check_timeout() noexcept {
        if (clock_ == nullptr)
            return false;
        return check_timeout(clock_());
    }

    bool check_timeout(std::uint64_t now_ns) noexcept {
        if (source_timeout_ns_ == 0 || last_event_ns_ == 0 || now_ns < last_event_ns_ ||
            now_ns - last_event_ns_ < source_timeout_ns_)
            return false;
        const auto output = tracker_.advance(now_ns - last_event_ns_, source_timeout_ns_);
        last_event_ns_ = now_ns;
        bool cancelled = false;
        for (const auto& item : output.events_view()) {
            cancelled = true;
            (void)fan_out(item);
        }
        return cancelled;
    }

    bool try_pop_ui(InteractionEvent& event) noexcept {
        return ui_.pop(event);
    }

    bool try_pop_audio(InteractionEvent& event) noexcept {
        return audio_.pop(event);
    }

    std::uint64_t ui_overflow_count() const noexcept {
        return ui_.queue.overflow_count();
    }
    std::uint64_t audio_overflow_count() const noexcept {
        return audio_.queue.overflow_count();
    }

    /// Terminal events (release or cancel) that could not be kept because a
    /// consumer's overflow lane was full.
    std::uint64_t pending_cancel_dropped_count() const noexcept {
        return pending_dropped_.load(std::memory_order_relaxed);
    }

    void reset() noexcept {
        const auto output = tracker_.reset();
        for (const auto& item : output.events_view())
            (void)fan_out(item);
        last_event_ns_ = 0;
    }

  private:
    static bool is_terminal(InteractionPhase phase) noexcept {
        return phase == InteractionPhase::release || phase == InteractionPhase::cancel;
    }

    // One consumer's delivery state. Everything in `queue` is older than
    // everything in `lane`: the producer sends an event to the queue only while
    // the lane is empty, and the consumer drains the queue before the lane. A
    // terminal event the queue had no room for waits in the lane, so it arrives
    // in order and is never overtaken by a later event for the same object id.
    struct Consumer {
        // The lane must always have room for the terminal events its contents
        // and the live objects will need, or a consumer could keep an object
        // nobody can end. Each non-terminal event in the lane can add one
        // terminal behind it, and each live object one more, so a non-terminal
        // event is admitted only while twice the lane size plus MaxObjects
        // still fits.
        static constexpr std::size_t kLaneCapacity = 4 * MaxObjects + 2;

        SpscQueue<InteractionEvent, QueueCapacity> queue;
        SpscQueue<InteractionEvent, kLaneCapacity> lane;
        // Objects this consumer has been sent a non-terminal event for and not
        // yet a terminal one. Producer thread only.
        std::array<std::uint32_t, MaxObjects> held{};
        std::size_t held_count = 0;

        bool pop(InteractionEvent& event) noexcept {
            return queue.try_pop(event) || lane.try_pop(event);
        }

        bool lane_admits_non_terminal() const noexcept {
            return !lane.empty() && 2 * (lane.size_approx() + 1) + MaxObjects <= kLaneCapacity;
        }

        std::size_t find(std::uint32_t object_id) const noexcept {
            for (std::size_t i = 0; i < held_count; ++i)
                if (held[i] == object_id)
                    return i;
            return held_count;
        }
        void hold(std::uint32_t object_id) noexcept {
            if (find(object_id) == held_count)
                held[held_count++] = object_id;
        }
        void release(std::size_t index) noexcept {
            held[index] = held[--held_count];
        }
    };

    // True when the consumer has the event, will receive it in order, or has
    // nothing to end. A non-terminal event the queue cannot take is not
    // retained: the caller cancels the live objects instead.
    bool deliver(Consumer& consumer, const InteractionEvent& event) noexcept {
        const bool terminal = is_terminal(event.phase);
        const auto index = consumer.find(event.object_id);
        if (terminal && index == consumer.held_count)
            return true; // the consumer never saw this object start
        if (!terminal && index == consumer.held_count && consumer.held_count == MaxObjects)
            return false;
        bool placed = consumer.lane.empty() && consumer.queue.try_push(event);
        if (!placed) {
            if (!terminal && !consumer.lane_admits_non_terminal())
                return false;
            placed = consumer.lane.try_push(event);
        }
        if (!placed) {
            if (terminal)
                pending_dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (terminal)
            consumer.release(index);
        else
            consumer.hold(event.object_id);
        return true;
    }

    bool fan_out(const InteractionEvent& event) noexcept {
        const bool ui_delivered = deliver(ui_, event);
        const bool audio_delivered = deliver(audio_, event);
        return ui_delivered && audio_delivered;
    }

    InteractionTracker<MaxObjects> tracker_;
    Consumer ui_;
    Consumer audio_;
    std::atomic<std::uint64_t> pending_dropped_{0};
    std::uint64_t last_event_ns_ = 0;
    std::uint64_t source_timeout_ns_ = 0;
    Clock clock_ = nullptr;
};

} // namespace pulp::runtime
