#pragma once

#include <span>
#include <string_view>

namespace pulp::vellum_audio {

/// A widget a design reaches by stable data-display id. A design node whose
/// audio widget kind is meter, waveform or spectrum is built through
/// `vellum::view::make_data_display(id)`, so `register_audio_widgets()` must
/// have installed the id first.
struct MaterializedAudioWidget {
    std::string_view id;         ///< data-display id, e.g. "pulp.level"
    std::string_view class_name; ///< the view the id constructs
};

/// A retained widget that a design cannot instantiate. Vellum's design
/// materializer has no widget kind for it, and its constructor needs data a
/// design node does not carry (a band model, a sample buffer, a note source,
/// a processor), so it is built by the host in code.
struct ProgrammaticAudioWidget {
    std::string_view class_name; ///< unqualified class in `pulp::vellum_audio`
    std::string_view header;     ///< header under `pulp/vellum_audio/`
};

/// Widgets `register_audio_widgets()` makes reachable from a design.
std::span<const MaterializedAudioWidget> materialized_audio_widgets();

/// Retained widgets that are programmatic only. The list is mirrored in the
/// package README; a test fails when the two drift or when a listed widget
/// becomes reachable through the data-display registry.
std::span<const ProgrammaticAudioWidget> programmatic_audio_widgets();

} // namespace pulp::vellum_audio
