// Ship-safety symbol-absence fixture (live-swap item 1.12 / D5).
//
// Built twice by test/CMakeLists.txt: a DEV binary (watcher gated ON + the
// fixture force-emit mark) and a SHIP binary (PULP_RELOAD_DEV_WATCHER=0). The
// reload_ship_symbol_check.cmake test nm's both and asserts the dev filesystem
// watcher symbol is present in dev and ABSENT in ship — proving a shipping build
// carries no filesystem-watch / auto-dlopen entry point.
#include <pulp/format/legacy_view.hpp>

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
    FixtureShell shell;  // force class emission
    (void)shell.descriptor();
    return 0;
}
