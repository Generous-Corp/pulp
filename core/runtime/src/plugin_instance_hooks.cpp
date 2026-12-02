#include <pulp/runtime/plugin_instance_hooks.hpp>

#include <atomic>

namespace pulp::runtime {

namespace {

// Constant-initialized, so a hook registered from another image's static
// initializer finds the table ready whatever the initialization order.
std::atomic<PluginInstanceHook> g_hooks[kMaxPluginInstanceHooks] = {};

} // namespace

bool add_plugin_instance_hook(PluginInstanceHook hook) noexcept {
    if (hook == nullptr)
        return false;
    for (auto& slot : g_hooks) {
        PluginInstanceHook expected = nullptr;
        if (slot.compare_exchange_strong(expected, hook, std::memory_order_acq_rel))
            return true;
        if (expected == hook)
            return true;
    }
    return false;
}

void notify_plugin_instance_created(std::string_view bundle_id) noexcept {
    for (auto& slot : g_hooks) {
        const auto hook = slot.load(std::memory_order_acquire);
        if (hook == nullptr)
            break;
        hook(bundle_id);
    }
}

} // namespace pulp::runtime
