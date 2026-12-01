// reloadable_shell.hpp compiled with PULP_FORMAT_LEGACY_VIEW=0, the view
// poison forced in and no pulp/view header on the include path: the shell a
// hot-reload plug-in builds on must compile in an SDK whose UI comes from
// Vellum, where it is the view-free ReloadableShellCore.

#include <pulp/format/reload/reloadable_shell.hpp>

#include <memory>
#include <type_traits>

static_assert(std::is_base_of_v<pulp::format::reload::ReloadableShellCore,
                                pulp::format::reload::ReloadableShell>);

std::unique_ptr<pulp::format::Processor> pulp_test_make_ui_free_reloadable_shell() {
    return std::make_unique<pulp::format::reload::ReloadableShell>("unused-logic-path");
}
