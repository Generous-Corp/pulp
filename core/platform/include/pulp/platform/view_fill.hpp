#pragma once

/// @file
/// Keeping a plug-in editor's native view the size of the view its host gave
/// it, on macOS.

#include <memory>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace pulp::platform {

/// Holds a view filling its superview until destroyed.
class SuperviewFill {
  public:
    virtual ~SuperviewFill() = default;
};

#if defined(__APPLE__) && TARGET_OS_OSX
/// From now on `view` (NSView*, already in a superview) takes its superview's
/// bounds whenever the superview's frame changes, instead of autoresizing by
/// the change. A format that states every size (VST3 onSize, CLAP set_size)
/// sizes the view itself, so autoresizing added the same step a second time
/// when the host resized its own view afterwards. Null without a superview.
std::unique_ptr<SuperviewFill> fill_superview_on_resize(void* view);
#else
inline std::unique_ptr<SuperviewFill> fill_superview_on_resize(void*) {
    return nullptr;
}
#endif

} // namespace pulp::platform
