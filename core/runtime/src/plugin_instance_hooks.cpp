#include <pulp/runtime/plugin_instance_hooks.hpp>

#include "plugin_instance_hook_table.hpp"

namespace pulp::runtime {

namespace {

constinit detail::PluginInstanceHookTable g_hooks;

} // namespace

bool add_plugin_instance_hook(PluginInstanceHook hook) noexcept {
    return g_hooks.add(hook);
}

void notify_plugin_instance_created(std::string_view bundle_id) noexcept {
    g_hooks.notify(bundle_id);
}

} // namespace pulp::runtime
