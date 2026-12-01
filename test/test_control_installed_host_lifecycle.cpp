#include "../inspect/src/control_installed_host_test_access.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>

TEST_CASE("installed host joins its heartbeat worker when owner construction fails",
          "[inspect][control][host][lifecycle]") {
    CHECK_THROWS_WITH(
        pulp::inspect::detail::ControlInstalledHostTestAccess::
            fail_owner_construction_after_heartbeat_start(),
        "installed host owner construction failed");
}

TEST_CASE("installed host state destruction synchronizes heartbeat shutdown",
          "[inspect][control][host][lifecycle]") {
    CHECK(pulp::inspect::detail::ControlInstalledHostTestAccess::
              state_destruction_waits_for_heartbeat_mutex());
}

TEST_CASE("installed host composes Motion exactly when a factory and an inspector come together",
          "[inspect][control][host][lifecycle]") {
    using Access = pulp::inspect::detail::ControlInstalledHostTestAccess;
    CHECK(Access::motion_pairing_valid(true, true));
    CHECK(Access::motion_pairing_valid(false, false));
    // An inspector with no factory would silently drop trace control; a factory
    // with no inspector would build Motion over nothing.
    CHECK_FALSE(Access::motion_pairing_valid(false, true));
    CHECK_FALSE(Access::motion_pairing_valid(true, false));
}
