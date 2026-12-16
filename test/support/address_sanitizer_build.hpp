#pragma once

// True when this translation unit is compiled with AddressSanitizer.
//
// Some tests assume properties an ASan build changes on purpose: stack frames
// are larger, so a recursion the engine stops on stack depth ends before a
// fixed cap, and every operation runs several times slower, so a wall-clock
// ratio between two code paths stops meaning anything. Such a test relaxes
// that one assertion under ASan and keeps it everywhere else. Detection is the
// compiler's own, so it holds whatever the build system passes, and it is
// false for the other sanitizers.
//
// test_address_sanitizer_build_guard.cpp checks the answer against what CMake
// configured, so a detector that is always false or always true fails.

namespace pulp::test {

#if defined(__SANITIZE_ADDRESS__)
inline constexpr bool kAddressSanitizerBuild = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
inline constexpr bool kAddressSanitizerBuild = true;
#else
inline constexpr bool kAddressSanitizerBuild = false;
#endif
#else
inline constexpr bool kAddressSanitizerBuild = false;
#endif

} // namespace pulp::test
