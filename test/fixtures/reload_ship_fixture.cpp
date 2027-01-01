// The same shell exercises the inherited profile and both forced controls.
// CTest supplies the environment so the harness cannot introduce a marker.
#if !defined(PULP_RELOAD_DEV_WATCHER) || !defined(PULP_RELOAD_DEV_ENV)
#error "The target must supply both reload flags before the shell header sets defaults"
#endif

#include <pulp/format/legacy_view.hpp>

#include <string>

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
#if !defined(PULP_RELOAD_PROFILE_EXPECTED) || !defined(PULP_RELOAD_ENV_EXPECTED)
#error "The profile fixture needs independent watcher and environment expectations"
#endif
    static_assert(PULP_RELOAD_DEV_WATCHER == PULP_RELOAD_PROFILE_EXPECTED,
                  "consumer must receive the same watcher profile as format-core");

    FixtureShell from_env;
#if PULP_RELOAD_ENV_EXPECTED
    if (from_env.logic_path() != "/dev/null/env-logic.dylib")
        return 2;
#else
    if (!from_env.logic_path().empty())
        return 3;
#endif
    const std::string explicit_path = "/dev/null/explicit-logic.dylib";
    FixtureShell explicit_shell(explicit_path);
    if (explicit_shell.logic_path() != explicit_path)
        return 4;
    (void)from_env.descriptor();
    return 0;
}
