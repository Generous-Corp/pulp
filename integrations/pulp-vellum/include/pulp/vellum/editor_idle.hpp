#pragma once

/// @file
/// `EditorIdleTarget`, the hook a hosted Vellum view mixes in to get the
/// editor's idle tick. It names no other type, so a view header can implement
/// it without pulling in the editor-host contract.

namespace pulp::vellum {

/// A view that wants the editor's idle tick. Mix it into a `vellum::view::View`
/// subclass anywhere in the hosted tree; `ViewEditorFactory` editors call
/// `editor_idle()` on every idle tick while attached.
class EditorIdleTarget {
  public:
    virtual void editor_idle() = 0;

  protected:
    ~EditorIdleTarget() = default;
};

} // namespace pulp::vellum
