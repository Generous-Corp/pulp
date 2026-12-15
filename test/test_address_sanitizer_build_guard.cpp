// Proves the ASan detector used to relax a few tests points the right way.
//
// A detector stuck on false never relaxes anything and the ASan lane stays
// red; one stuck on true silently drops the assertion on every other lane.
// PULP_TEST_EXPECT_ASAN is 1 only when CMake configured PULP_SANITIZER=address,
// so each lane asserts its own direction.

#include "support/address_sanitizer_build.hpp"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("the AddressSanitizer detector matches the configured sanitizer",
          "[sanitizer-guard]") {
#if defined(PULP_TEST_EXPECT_ASAN)
    REQUIRE(pulp::test::kAddressSanitizerBuild);
#else
    REQUIRE_FALSE(pulp::test::kAddressSanitizerBuild);
#endif
}
