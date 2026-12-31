// The contract-editor standalone on Windows and desktop Linux, in an SDL window
// (standalone_contract_editor_sdl_window.hpp).

#include "standalone_contract_editor_sdl_platform.hpp"

#include <pulp/format/detail/standalone_contract_editor.hpp>

namespace pulp::format::detail {

bool standalone_contract_editor_supported() {
    return true;
}

// The editor's text fields are its own: no native text control tells the app
// that one of them has the keyboard.
bool standalone_text_input_has_focus() {
    return false;
}

bool run_standalone_contract_editor(Processor& processor, state::StateStore& store,
                                    EditorFactory& factory,
                                    const StandaloneContractEditorOptions& options) {
    return run_sdl_contract_editor(processor, store, factory, options);
}

} // namespace pulp::format::detail
