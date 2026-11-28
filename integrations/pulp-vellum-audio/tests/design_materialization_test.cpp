// What a design can instantiate from this package. Meter, waveform and
// spectrum nodes materialize through the data-display ids that
// register_audio_widgets() installs, and bind through Vellum's native import
// binding. Every other retained widget is programmatic only: the manifest in
// design_materialization.hpp, the package README and the registry must agree.
#include <pulp/vellum_audio/audio_inspector_panel.hpp>
#include <pulp/vellum_audio/audio_widget_registration.hpp>
#include <pulp/vellum_audio/audio_widgets.hpp>
#include <pulp/vellum_audio/design_materialization.hpp>
#include <pulp/vellum_audio/multi_meter.hpp>
#include <pulp/vellum_audio/spectrogram_view.hpp>
#include <pulp/vellum_audio/waveform_view.hpp>

#include <vellum/view/data_display.hpp>
#include <vellum/view/design_import.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <typeindex>
#include <vector>

#ifndef PULP_VELLUM_AUDIO_README
#error "PULP_VELLUM_AUDIO_README must name the package README"
#endif

using namespace pulp::vellum_audio;
namespace vv = ::vellum::view;

namespace {

vv::IRNode node(std::string name, vv::AudioWidgetType kind, std::string anchor) {
    vv::IRNode n;
    n.type = "frame";
    n.name = std::move(name);
    n.audio_widget = kind;
    n.stable_anchor_id = std::move(anchor);
    return n;
}

vv::DesignIR minimal_design() {
    vv::DesignIR ir;
    ir.root.type = "frame";
    ir.root.name = "root";
    ir.root.stable_anchor_id = "root";

    auto meter = node("level", vv::AudioWidgetType::meter, "a.meter");
    meter.attributes = {{"pulpRouteId", "route.meter"}, {"pulpMeterValueKey", "value:out_level"}};
    auto wave = node("scope", vv::AudioWidgetType::waveform, "a.wave");
    wave.attributes = {{"pulpRouteId", "route.wave"},
                       {"pulpParamKey", "osc.shape"},
                       {"pulpWaveformShape", "sine"}};
    auto bins = node("spectrum", vv::AudioWidgetType::spectrum, "a.bins");
    ir.root.children = {meter, wave, bins};
    return ir;
}

struct Recorder final : vv::NativeImportBindingContext {
    struct Level {
        std::string route, value_key;
        vv::LevelDisplay* display;
    };
    struct Series {
        std::string route, param, shape;
        vv::SeriesDisplay* display;
    };
    std::vector<Level> levels;
    std::vector<Series> series;
    void bind_level_display(vv::View&, vv::LevelDisplay& d,
                            const vv::NativeImportMeterBindingDescriptor& m) override {
        levels.push_back({std::string(m.route_id), std::string(m.value_key), &d});
    }
    void bind_series_display(vv::View&, vv::SeriesDisplay& d,
                             const vv::NativeImportWaveformBindingDescriptor& w) override {
        series.push_back(
            {std::string(w.route_id), std::string(w.param_key), std::string(w.shape), &d});
    }
};

void collect(vv::View& view, std::vector<vv::View*>& out) {
    out.push_back(&view);
    for (std::size_t i = 0; i < view.child_count(); ++i)
        collect(*view.child_at(i), out);
}

template <typename T> T* find_one(vv::View& root) {
    std::vector<vv::View*> all;
    collect(root, all);
    T* found = nullptr;
    for (auto* v : all)
        if (auto* t = dynamic_cast<T*>(v)) {
            REQUIRE(found == nullptr);
            found = t;
        }
    return found;
}

std::set<std::string> readme_programmatic_list() {
    std::ifstream in(PULP_VELLUM_AUDIO_README);
    REQUIRE(in.good());
    std::set<std::string> names;
    std::string line;
    bool in_section = false;
    while (std::getline(in, line)) {
        if (line.rfind("## ", 0) == 0)
            in_section = line == "## Programmatic-only widgets";
        else if (in_section && line.rfind("- `", 0) == 0)
            names.insert(line.substr(3, line.find('`', 3) - 3));
    }
    return names;
}

} // namespace

TEST_CASE("Meter, waveform and spectrum nodes materialize as the registered widgets and bind",
          "[pulp-vellum-audio][materialize]") {
    vv::clear_data_displays();
    register_audio_widgets();

    const auto ir = minimal_design();
    auto root = vv::build_native_view_tree(ir, ir.asset_manifest);
    REQUIRE(root);

    auto* meter = find_one<LevelMeter>(*root);
    auto* wave = find_one<WaveformView>(*root);
    auto* bins = find_one<AnalyzerScope>(*root);
    REQUIRE(meter);
    REQUIRE(wave);
    REQUIRE(bins);

    Recorder ctx;
    vv::bind_native_view_tree(*root, ir, ctx);
    REQUIRE(ctx.levels.size() == 1);
    CHECK(ctx.levels[0].route == "route.meter");
    CHECK(ctx.levels[0].value_key == "value:out_level");
    CHECK(ctx.levels[0].display == static_cast<vv::LevelDisplay*>(meter));
    REQUIRE(ctx.series.size() == 1);
    CHECK(ctx.series[0].route == "route.wave");
    CHECK(ctx.series[0].param == "osc.shape");
    CHECK(ctx.series[0].shape == "sine");
    CHECK(ctx.series[0].display == static_cast<vv::SeriesDisplay*>(wave));
}

TEST_CASE("Without the registration a design builds placeholders, not the audio widgets",
          "[pulp-vellum-audio][materialize][control]") {
    vv::clear_data_displays();
    const auto ir = minimal_design();
    auto root = vv::build_native_view_tree(ir, ir.asset_manifest);
    REQUIRE(root);
    CHECK(find_one<LevelMeter>(*root) == nullptr);
    CHECK(find_one<WaveformView>(*root) == nullptr);
    CHECK(find_one<AnalyzerScope>(*root) == nullptr);
}

TEST_CASE("The materialized manifest is exactly what register_audio_widgets installs",
          "[pulp-vellum-audio][materialize][manifest]") {
    vv::clear_data_displays();
    register_audio_widgets();
    const auto manifest = materialized_audio_widgets();
    CHECK(vv::data_display_registration_count() == manifest.size());
    for (const auto& w : manifest) {
        INFO(w.id);
        CHECK(vv::has_data_display(w.id));
    }
}

TEST_CASE("The programmatic-only list matches the README and is not reachable from a design",
          "[pulp-vellum-audio][materialize][manifest]") {
    std::set<std::string> manifest;
    for (const auto& w : programmatic_audio_widgets())
        manifest.insert(std::string(w.class_name));
    CHECK(manifest.size() == programmatic_audio_widgets().size());
    CHECK(readme_programmatic_list() == manifest);

    // A programmatic widget is never also a materialized one.
    for (const auto& m : materialized_audio_widgets())
        CHECK(manifest.count(std::string(m.class_name)) == 0);

    // The registry holds only the materialized ids, so no design id can build
    // a programmatic widget.
    vv::clear_data_displays();
    register_audio_widgets();
    CHECK(vv::data_display_registration_count() == materialized_audio_widgets().size());
}

TEST_CASE("Each programmatic widget is constructible and absent from a materialized design",
          "[pulp-vellum-audio][materialize][manifest]") {
    const std::map<std::string, std::function<std::unique_ptr<vv::View>()>> factories{
        {"AudioInspectorPanel", [] { return std::make_unique<AudioInspectorPanel>(); }},
        {"AudioWaveformView", [] { return std::make_unique<AudioWaveformView>(); }},
        {"CorrelationMeter", [] { return std::make_unique<CorrelationMeter>(); }},
        {"MidiKeyboard", [] { return std::make_unique<MidiKeyboard>(); }},
        {"MultiMeter", [] { return std::make_unique<MultiMeter>(); }},
        {"SpectrogramView", [] { return std::make_unique<SpectrogramView>(); }},
        {"WaveformOverviewView", [] { return std::make_unique<WaveformOverviewView>(); }},
    };
    // Widgets without a cheap factory here are covered by their own suites;
    // the set below is the part of the manifest this test cannot construct.
    const std::set<std::string> covered_elsewhere{
        "EqCurveView",  "MusicalTypingKeyboard", "PianoRollPitchRuler", "PianoRollView",
        "StepGridView", "WaveformEditor",        "WaveformRecorderView"};

    vv::clear_data_displays();
    register_audio_widgets();
    const auto ir = minimal_design();
    auto root = vv::build_native_view_tree(ir, ir.asset_manifest);
    REQUIRE(root);
    std::vector<vv::View*> built;
    collect(*root, built);

    for (const auto& w : programmatic_audio_widgets()) {
        const std::string name(w.class_name);
        INFO(name);
        const auto it = factories.find(name);
        if (it == factories.end()) {
            CHECK(covered_elsewhere.count(name) == 1);
            continue;
        }
        auto fresh = it->second();
        REQUIRE(fresh);
        const auto& fresh_type = typeid(*fresh.get());
        for (auto* v : built)
            CHECK(std::type_index(typeid(*v)) != std::type_index(fresh_type));
    }
    for (const auto& [name, make] : factories)
        CHECK(std::any_of(programmatic_audio_widgets().begin(), programmatic_audio_widgets().end(),
                          [&](const auto& w) { return w.class_name == name; }));
}
