#pragma once

/// @file editor_drop_target.hpp
/// Files and text the user drags from another application onto an editor.
///
/// Most hosts need none of this: an editor's native view takes drops itself.
/// A host whose own window receives them instead, as the standalone's SDL
/// window does on Linux, hands them on through this interface. An editor that
/// takes drops implements it beside `Editor` on the same object, and a host
/// finds it with `editor_drop_target_of()`. It is a separate interface rather
/// than new `Editor` members so an editor built against an earlier header
/// keeps its vtable; without it, the host drops nothing on the editor.

#include <pulp/format/editor_host.hpp>

#include <string>
#include <vector>

namespace pulp::format {

/// What was dropped: files or text, never both.
struct EditorDrop {
    std::vector<std::string> files; ///< absolute paths, UTF-8
    std::string text;               ///< UTF-8, "\n" between lines; blank lines may be missing
};

/// One drag at a time: any number of `drag_moved()`, then one `dropped()` or
/// one `drag_left()`. A host that closes the editor during a drag calls
/// `drag_left()` before `detach()`.
///
/// Positions count from the top left of the parent the editor is attached to,
/// in that window's own units: pixels on Windows and X11, whatever the display
/// scale. Every member runs on the host's main thread.
class EditorDropTarget {
  public:
    /// A drag is over the editor. What it carries is known only at the drop.
    virtual void drag_moved(double x, double y) = 0;
    /// The user let go. True when the editor used the drop; the standalone
    /// ignores the answer.
    virtual bool dropped(const EditorDrop& drop, double x, double y) = 0;
    /// The drag left the editor or was given up.
    virtual void drag_left() = 0;

  protected:
    ~EditorDropTarget() = default;
};

/// The drop interface of `editor`, or null when it takes no drops this way.
inline EditorDropTarget* editor_drop_target_of(Editor* editor) {
    return dynamic_cast<EditorDropTarget*>(editor);
}

} // namespace pulp::format
