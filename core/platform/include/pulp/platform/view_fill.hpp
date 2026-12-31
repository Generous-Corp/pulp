#pragma once

/// @file
/// Keeping a plug-in editor's native view the size of the view its host gave
/// it, on macOS.

#include <cstdint>
#include <memory>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace pulp::platform {

/// Holds a view in its superview until destroyed.
class SuperviewFill {
  public:
    virtual ~SuperviewFill() = default;

    /// Record the host rectangle and the constrained rectangle the editor took.
    /// A later parent-frame notification for that host rectangle must preserve
    /// the constrained editor frame instead of expanding it back to the host.
    virtual void set_host_size(std::uint32_t host_width, std::uint32_t host_height,
                               std::uint32_t editor_width, std::uint32_t editor_height) = 0;

    /// The view is being kept larger than the area its host gave it (a size
    /// below the editor's smallest). While it is, a view taller than its
    /// superview hangs from the superview's top, so what is cut off is the
    /// bottom and not the header.
    virtual void set_larger_than_host(bool larger) = 0;
};

#if defined(__APPLE__) && TARGET_OS_OSX
/// Ties `view` (NSView*, already in a superview) to it. With `fill`, the view
/// takes its superview's bounds whenever the superview's frame changes, instead
/// of autoresizing by the change: a format that states every size (VST3 onSize,
/// CLAP set_size) sizes the view itself, so autoresizing added the same step a
/// second time when the host resized its own view afterwards. Without `fill`
/// the view's own sizing is left alone. Null without a superview.
std::unique_ptr<SuperviewFill> fill_superview_on_resize(void* view, bool fill = true);
#else
inline std::unique_ptr<SuperviewFill> fill_superview_on_resize(void*, bool = true) {
    return nullptr;
}
#endif

} // namespace pulp::platform
