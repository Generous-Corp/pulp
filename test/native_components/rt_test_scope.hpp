// Test-only no-alloc scope for the native-component RT-safety hook.
//
// pulp::runtime::ScopedNoAlloc is a no-op under NDEBUG, so a death-test that
// relied on it would pass or fail depending on the build type. This guard is
// ALWAYS active in test builds, so the RT-safety self-test is deterministic
// regardless of Debug/Release. The strong override of
// pulp_rt_trap_if_no_alloc_scope (rt_intercept_test_support.cpp) aborts when
// either this guard OR ScopedNoAlloc reports an active scope.
#pragma once

#include <cstddef>

namespace pulp::native_components::test {

// Enter on every thread that runs an RT region under test. Reentrant.
class RtNoAllocScope {
public:
    RtNoAllocScope() noexcept;
    ~RtNoAllocScope() noexcept;
    RtNoAllocScope(const RtNoAllocScope&) = delete;
    RtNoAllocScope& operator=(const RtNoAllocScope&) = delete;
};

// True while at least one RtNoAllocScope is alive on the calling thread.
bool rt_test_in_no_alloc_scope() noexcept;

// Counts attempts at the pthread entry points intercepted by the test binary.
// Does not suppress traps or prevent acquisition. Use only with locks that the
// fixture can acquire immediately. Nested probes count independently.
class RtLockAttemptProbe {
  public:
    RtLockAttemptProbe() noexcept;
    ~RtLockAttemptProbe() noexcept;
    RtLockAttemptProbe(const RtLockAttemptProbe&) = delete;
    RtLockAttemptProbe& operator=(const RtLockAttemptProbe&) = delete;

    std::size_t lock_attempts() const noexcept {
        return attempts_;
    }

  private:
    friend void rt_test_record_lock_attempt() noexcept;
    RtLockAttemptProbe* previous_ = nullptr;
    std::size_t attempts_ = 0;
};

void rt_test_record_lock_attempt() noexcept;

}  // namespace pulp::native_components::test
