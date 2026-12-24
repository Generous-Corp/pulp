#pragma once

#include <type_traits>

// Private root shared by the production session and the recording boundary
// test. Lifecycle forwarding stays in one implementation.
#include <pulp/runtime/log.hpp>
#include <pulp/vellum/editor.hpp>
#include <vellum/view/scripted_ui.hpp>

#if defined(PULP_VELLUM_AUDIO)
#include <pulp/vellum_audio/audio_widgets.hpp>
#endif

#include <cstdint>
#include <string>

namespace pulp::vellum::detail {

::vellum::view::ScriptedUiOptions script_options(const format::Processor& processor,
                                                 format::EditorHostKind host_kind);

template <typename Session> class ScriptedEditorRoot final : public ::vellum::view::View {
  public:
    ScriptedEditorRoot(EditorEnv& env, format::Processor& processor)
        : processor_(processor), preferred_(processor.view_size()),
          supports_reload_(processor.supports_editor_reload()),
#if defined(PULP_VELLUM_AUDIO)
          audio_widgets_(*this, env.visuals),
#endif
          session_(*this, env.params, script_options(processor, env.context.host_kind())) {
        set_theme(::vellum::view::Theme::dark());
        flex().direction = ::vellum::view::FlexDirection::column;
#if defined(PULP_VELLUM_AUDIO)
        ::pulp::vellum_audio::register_audio_widgets();
#endif
        session_.set_host_kind(env.context.host_kind() == format::EditorHostKind::standalone
                                   ? "standalone"
                                   : "plugin");
        std::string error;
        if (!session_.load(&error)) {
            runtime::log_error("Vellum scripted editor failed to load '{}': {}",
                               session_.script_label(), error);
            load_failed_ = true;
        }
#if defined(PULP_VELLUM_AUDIO)
        audio_widgets_.mount();
#endif
        if (supports_reload_)
            reload_generation_ = processor_.editor_reload_generation();
    }

    /// The document session pulp::vellum::Editor settles right after the open
    /// (settle_first_frame()), for a session that is a ScriptedEditorSession.
    ::vellum::view::ScriptedEditorSession* editor_first_frame_session()
        requires std::is_convertible_v<Session*, ::vellum::view::ScriptedEditorSession*>
    {
        return &session_;
    }

    /// A script that did not load opens no editor, so the host falls back to
    /// its own instead of showing an empty one.
    bool editor_failed_to_open() const {
        return load_failed_;
    }

    format::ViewSize editor_view_size() const {
        return preferred_;
    }

    void editor_opened() {
        auto* host = plugin_view_host();
        // The line a host test reads to tell this editor from a generated one;
        // the format adapters log the same `mode=..., gpu=...` pair for theirs.
        runtime::log_info("Vellum editor: opened '{}' (mode=scripted, gpu={})",
                          session_.script_label(), host != nullptr);
        if (host) {
            gpu_subscription_ = host->observe_gpu_surface(
                [this](const auto& status) { session_.attach_gpu_surface(status.surface); });
        }
    }

    void editor_closing() {
        gpu_subscription_ = {};
        session_.attach_gpu_surface(nullptr);
    }

    void editor_idle() {
        // ContractEditorSession reconciles store listeners before calling Editor::idle().
        if (supports_reload_) {
            const auto generation = processor_.editor_reload_generation();
            if (generation != reload_generation_) {
                // Record the change first. A refused reload keeps the last good
                // UI and would be refused again, so it is tried once per change,
                // not once per tick. The session's own file watcher reloads when
                // the script itself is edited.
                reload_generation_ = generation;
                std::string error;
                if (!session_.reload(&error))
                    runtime::log_error("Vellum scripted editor kept its last UI; '{}' failed to "
                                       "reload: {}",
                                       session_.script_label(), error);
            }
        }
        session_.poll();
#if defined(PULP_VELLUM_AUDIO)
        audio_widgets_.sample();
#endif
    }

  private:
    format::Processor& processor_;
    format::ViewSize preferred_;
    bool supports_reload_;
    bool load_failed_ = false;
    std::uint64_t reload_generation_ = 0;
#if defined(PULP_VELLUM_AUDIO)
    ::pulp::vellum_audio::detail::AudioWidgetSampler audio_widgets_;
#endif
    Session session_;
    ::vellum::view::PluginViewHost::GpuSurfaceSubscription gpu_subscription_;
};

} // namespace pulp::vellum::detail
