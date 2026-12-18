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
//
// The table belongs to the image that links pulp::runtime: pulp::runtime is a
// static library, so each plug-in image has its own, and a hook registered there
// sees only that image's instances. Registered code must stay loaded as long as
// the table can call it, which holds for a hook in the same image. A hook gets
// the bundle identifier as a view that is valid only for the call: an adapter
// may pass one backed by a temporary descriptor, so a hook that keeps it copies
// it.

#include <string_view>

namespace pulp::runtime {

using PluginInstanceHook = void (*)(std::string_view bundle_id) noexcept;

/// The most hooks one image's table holds.
inline constexpr int kMaxPluginInstanceHooks = 8;

/// Registers `hook`. Registering the same function again keeps one copy.
/// Static-initialization safe. Returns false when `hook` is null or the table
/// is full.
bool add_plugin_instance_hook(PluginInstanceHook hook) noexcept;

/// Runs every registered hook, in registration order, with the bundle
/// identifier of the plug-in whose instance the host is creating. Called by a
/// format adapter on the host's thread, before the instance does any work. It
/// marks an initialization attempt, not a success: an instance whose
/// initialization then fails (a CLAP factory that returns no processor, for
/// one) has still been announced, so a hook must not assume a live instance
/// follows.
void notify_plugin_instance_created(std::string_view bundle_id) noexcept;

} // namespace pulp::runtime
