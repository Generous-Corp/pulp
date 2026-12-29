// Test-only dyld interposition. A separate image observes calls from libc++
// as well as direct calls from a test executable. Forwarding stays in this
// image so dyld binds it to the original pthread functions.
#include <atomic>
#include <pthread.h>

namespace {
using Observer = void (*)() noexcept;
std::atomic<Observer> observer{nullptr};

void record_attempt() noexcept {
    // Acquire pairs with installation before a measured callback starts.
    if (const auto callback = observer.load(std::memory_order_acquire))
        callback();
}

int intercept_mutex_lock(pthread_mutex_t* mutex) {
    record_attempt();
    return pthread_mutex_lock(mutex);
}
int intercept_mutex_trylock(pthread_mutex_t* mutex) {
    record_attempt();
    return pthread_mutex_trylock(mutex);
}
int intercept_rwlock_rdlock(pthread_rwlock_t* lock) {
    record_attempt();
    return pthread_rwlock_rdlock(lock);
}
int intercept_rwlock_wrlock(pthread_rwlock_t* lock) {
    record_attempt();
    return pthread_rwlock_wrlock(lock);
}

struct Interposition {
    const void* replacement;
    const void* original;
};
__attribute__((used, section("__DATA,__interpose"))) const Interposition interpositions[] = {
    {reinterpret_cast<const void*>(&intercept_mutex_lock),
     reinterpret_cast<const void*>(&pthread_mutex_lock)},
    {reinterpret_cast<const void*>(&intercept_mutex_trylock),
     reinterpret_cast<const void*>(&pthread_mutex_trylock)},
    {reinterpret_cast<const void*>(&intercept_rwlock_rdlock),
     reinterpret_cast<const void*>(&pthread_rwlock_rdlock)},
    {reinterpret_cast<const void*>(&intercept_rwlock_wrlock),
     reinterpret_cast<const void*>(&pthread_rwlock_wrlock)},
};
} // namespace

extern "C" void pulp_test_set_lock_observer(Observer callback) noexcept {
    // Release publishes the observer before another thread enters a callback.
    observer.store(callback, std::memory_order_release);
}
