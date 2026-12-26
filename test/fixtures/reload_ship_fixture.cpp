// Ship-safety symbol-absence fixture (live-swap item 1.12 / D5).
//
// Built twice by test/CMakeLists.txt: a DEV binary (watcher gated ON + the
// fixture force-emit mark) and a SHIP binary (PULP_RELOAD_DEV_WATCHER=0). The
// reload_ship_symbol_check.cmake test nm's both and asserts the dev filesystem
// watcher symbol is present in dev and ABSENT in ship — proving a shipping build
// carries no filesystem-watch / auto-dlopen entry point.
#include <pulp/format/legacy_view.hpp>

#include <cstdlib>
#include <filesystem>
#include <unistd.h>

// The watcher lives in the view-free shell core. A format layer built without
// Pulp's view (PULP_FORMAT_LEGACY_VIEW=0) has no ReloadableShell, which only
// adds create_view() forwarding, so the fixture emits the core there.
#if PULP_FORMAT_LEGACY_VIEW
#include <pulp/format/reload/reloadable_shell.hpp>
using FixtureShell = pulp::format::reload::ReloadableShell;
#else
#include <pulp/format/reload/reloadable_shell_core.hpp>
using FixtureShell = pulp::format::reload::ReloadableShellCore;
#endif

int main() {
#ifndef PULP_RELOAD_PROFILE_EXPECTED
#error "PULP_RELOAD_PROFILE_EXPECTED must be set by the profile-control fixture"
#endif
    static_assert(PULP_RELOAD_DEV_WATCHER == PULP_RELOAD_PROFILE_EXPECTED,
                  "consumer must receive the same watcher profile as format-core");

    // Environment lookup is development-only. An explicit constructor path
    // always wins in both profiles, and a release profile ignores the env path.
    // Keep the exercised paths in a private directory so an unrelated file
    // cannot be loaded by the test runner through load_initial().
    char temp_template[] = "/tmp/pulp-reload-profile-XXXXXX";
    char* temp_dir = mkdtemp(temp_template);
    if (!temp_dir)
        return 5;
    const std::filesystem::path private_dir(temp_dir);
    const std::string env_path = (private_dir / "env-logic.dylib").string();
    const std::string explicit_path = (private_dir / "explicit-logic.dylib").string();
    setenv("PULP_RELOAD_LOGIC_PATH", env_path.c_str(), 1);
    FixtureShell from_env;
#if PULP_RELOAD_PROFILE_EXPECTED
    if (from_env.logic_path() != env_path) {
        std::filesystem::remove_all(private_dir);
        return 2;
    }
#else
    if (!from_env.logic_path().empty()) {
        std::filesystem::remove_all(private_dir);
        return 3;
    }
#endif
    FixtureShell explicit_shell(explicit_path);
    if (explicit_shell.logic_path() != explicit_path) {
        std::filesystem::remove_all(private_dir);
        return 4;
    }
    unsetenv("PULP_RELOAD_LOGIC_PATH");
    std::filesystem::remove_all(private_dir);

    FixtureShell shell; // force class emission
    (void)shell.descriptor();
    return 0;
}
