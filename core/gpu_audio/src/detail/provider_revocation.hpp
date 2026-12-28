#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

namespace pulp::gpu_audio::detail {

// One transport owns the mirror for its entire lifetime. A backend can outlive
// the transport, or finish draining after another backend has taken its place.
// Its old ticket must never retire the new binding.
class ProviderRevocationMirror {
  public:
    // Serialized host only, during prepare. Zero means no valid binding.
    std::uint64_t activate() noexcept {
        if (++serial_ == 0)
            ++serial_;
        active_.store(serial_, std::memory_order_release);
        return serial_;
    }

    void retire(std::uint64_t ticket) noexcept {
        // Only publish revocation for this binding. No retry on a different
        // ticket: a subsequent prepare has already replaced this backend.
        (void)active_.compare_exchange_strong(ticket, 0, std::memory_order_release,
                                              std::memory_order_relaxed);
    }

    bool revoked(std::uint64_t ticket) const noexcept {
        return ticket != 0 && active_.load(std::memory_order_acquire) != ticket;
    }

  private:
    std::uint64_t serial_ = 0;
    std::atomic<std::uint64_t> active_{0};
};

// Host-side binding and worker-side revocation are serialized with prepare
// and release. Readers touch only their own mirror or the backend's local bit.
class ProviderRevocation {
  public:
    ~ProviderRevocation() {
        revoke();
    }

    std::uint64_t bind(const std::shared_ptr<ProviderRevocationMirror>& mirror) noexcept {
        if (mirror_)
            mirror_->retire(ticket_);
        mirror_ = mirror;
        ticket_ = mirror_->activate();
        if (revoked())
            mirror_->retire(ticket_);
        return ticket_;
    }

    void revoke() noexcept {
        if (mirror_)
            mirror_->retire(ticket_);
        revoked_.store(true, std::memory_order_release);
    }

    // A new preparation cannot reactivate a prior transport's ticket.
    void restore() noexcept {
        revoked_.store(false, std::memory_order_release);
    }
    bool revoked() const noexcept {
        return revoked_.load(std::memory_order_acquire);
    }

  private:
    std::atomic<bool> revoked_{false};
    std::shared_ptr<ProviderRevocationMirror> mirror_;
    std::uint64_t ticket_ = 0;
};

} // namespace pulp::gpu_audio::detail
