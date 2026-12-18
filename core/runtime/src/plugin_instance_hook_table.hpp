#pragma once

// The state machine behind add_plugin_instance_hook() and
// notify_plugin_instance_created(). It is a class rather than file-local state
// so a test can fill an instance of its own; the image has exactly one process
// instance (plugin_instance_hooks.cpp). Its constructor is constexpr, so that
// instance is constant-initialized and a hook registered from any static
// initializer finds it ready whatever the initialization order.

#include <pulp/runtime/plugin_instance_hooks.hpp>

#include <atomic>

namespace pulp::runtime::detail {

class PluginInstanceHookTable {
  public:
    constexpr PluginInstanceHookTable() noexcept = default;
    PluginInstanceHookTable(const PluginInstanceHookTable&) = delete;
    PluginInstanceHookTable& operator=(const PluginInstanceHookTable&) = delete;

    bool add(PluginInstanceHook hook) noexcept {
        if (hook == nullptr)
            return false;
        for (auto& slot : slots_) {
            PluginInstanceHook expected = nullptr;
            if (slot.compare_exchange_strong(expected, hook, std::memory_order_acq_rel))
                return true;
            if (expected == hook)
                return true;
        }
        return false;
    }

    void notify(std::string_view bundle_id) const noexcept {
        for (const auto& slot : slots_) {
            const auto hook = slot.load(std::memory_order_acquire);
            if (hook == nullptr)
                break;
            hook(bundle_id);
        }
    }

  private:
    std::atomic<PluginInstanceHook> slots_[kMaxPluginInstanceHooks] = {};
};

} // namespace pulp::runtime::detail
