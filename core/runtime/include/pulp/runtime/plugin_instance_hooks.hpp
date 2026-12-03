#pragma once

// Functions a library registers to run whenever a plug-in format adapter
// creates an instance, with the plug-in's bundle identifier.
//
// A library that needs per-plug-in process setup before the instance can do any
// work registers a hook at static initialization; the format adapters (CLAP,
// VST3, AU v2 and v3) call notify_plugin_instance_created() as the host creates
// each instance. In a tree whose GPU device layer is Vellum's provider library,
// that layer uses it to register Dawn's bootstrap with the plug-in's bundle. The
// runtime itself knows nothing about either side.

#include <string_view>

namespace pulp::runtime {

using PluginInstanceHook = void (*)(std::string_view bundle_id) noexcept;

/// The most hooks a process holds.
inline constexpr int kMaxPluginInstanceHooks = 8;

/// Registers `hook`. Registering the same function again keeps one copy.
/// Static-initialization safe. Returns false when `hook` is null or the table
/// is full.
bool add_plugin_instance_hook(PluginInstanceHook hook) noexcept;

/// Runs every registered hook, in registration order, with the bundle
/// identifier of the plug-in whose instance the host is creating. Called by a
/// format adapter on the host's thread, before the instance does any work.
void notify_plugin_instance_created(std::string_view bundle_id) noexcept;

} // namespace pulp::runtime
