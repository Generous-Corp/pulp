#pragma once

// True when this translation unit is compiled without optimisation (-O0).
//
// Some assertions only hold for optimised code: a table-driven loop is not
// faster than a bitwise one, and interpreter frames are several times larger,
// so a recursion the engine stops on stack depth ends before a fixed cap. Such
// a test relaxes that one assertion here and keeps it everywhere else.
// MSVC defines no macro for this, so it reads as optimised there and the
// assertions stay on.
//
// test_address_sanitizer_build_guard.cpp checks the answer against the
// configuration CMake built, so a stuck detector fails.

namespace pulp::test {

#if !defined(_MSC_VER) && !defined(__OPTIMIZE__)
inline constexpr bool kUnoptimisedBuild = true;
#else
inline constexpr bool kUnoptimisedBuild = false;
#endif

} // namespace pulp::test
