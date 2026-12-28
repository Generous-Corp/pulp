#pragma once

#include <cstring>
#include <memory>
#include <new>

namespace pulp::test {

// Destroys a provider but keeps its memory, filled with bytes that are no valid
// pointer. A program that still uses the provider then always crashes, whatever
// the allocator does with freed memory.
template <typename Provider> class DestroyedProvider {
  public:
    explicit DestroyedProvider(std::unique_ptr<Provider> provider) : storage_(provider.release()) {
        std::destroy_at(static_cast<Provider*>(storage_));
        std::memset(storage_, 0xA5, sizeof(Provider));
    }
    ~DestroyedProvider() {
        ::operator delete(storage_);
    }
    DestroyedProvider(const DestroyedProvider&) = delete;
    DestroyedProvider& operator=(const DestroyedProvider&) = delete;

  private:
    void* storage_;
};

} // namespace pulp::test
