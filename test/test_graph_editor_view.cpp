#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include <pulp/canvas/canvas.hpp>
#include <pulp/host/signal_graph.hpp>
#include <pulp/host/custom_node_type.hpp>
#include <pulp/host/graph_history.hpp>
#include <pulp/view/input_events.hpp>
#include <pulp/view/pointer_dispatch.hpp>
#include <pulp/view/screenshot.hpp>
#include <pulp/view/widgets/graph_editor_view.hpp>
#include "support/unique_temp_dir.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

using pulp::canvas::DrawCommand;
using pulp::canvas::RecordingCanvas;
using pulp::host::SignalGraph;
using pulp::view::MouseEvent;
using pulp::view::Point;
using pulp::view::KeyCode;
using pulp::view::KeyEvent;
using pulp::view::GestureEvent;
using pulp::view::GesturePhase;
using pulp::view::kModCmd;
using pulp::view::kModCtrl;
using pulp::view::kModAlt;
using pulp::view::kModShift;
using pulp::view::widgets::GraphEditorView;

namespace {

constexpr float kNodeW = 160.0f;
#if defined(__APPLE__)
constexpr uint16_t kMainModifier = kModCmd;
#else
constexpr uint16_t kMainModifier = kModCtrl;
#endif

Point output_port(float node_x, float node_y = 10.0f) {
    return {node_x + kNodeW, node_y + 24.0f};
}

Point input_port(float node_x, float node_y = 10.0f) {
    return {node_x, node_y + 24.0f};
}

MouseEvent modifier_event(uint16_t modifiers) {
    MouseEvent event;
    event.modifiers = modifiers;
    return event;
}

bool has_fill_rect(const RecordingCanvas& canvas, float x, float y, float w, float h) {
    return std::any_of(canvas.commands().begin(),
                       canvas.commands().end(),
                       [&](const DrawCommand& cmd) {
                           return cmd.type == DrawCommand::Type::fill_rect &&
                                  cmd.f[0] == x && cmd.f[1] == y &&
                                  cmd.f[2] == w && cmd.f[3] == h;
                       });
}

bool has_text(const RecordingCanvas& canvas, const std::string& text) {
    return std::any_of(canvas.commands().begin(),
                       canvas.commands().end(),
                       [&](const DrawCommand& cmd) {
                           return cmd.type == DrawCommand::Type::fill_text &&
                                  cmd.text == text;
                       });
}

bool has_stroke_color(const RecordingCanvas& canvas, pulp::canvas::Color color) {
    return std::any_of(canvas.commands().begin(),
                       canvas.commands().end(),
                       [&](const DrawCommand& cmd) {
                           return cmd.type == DrawCommand::Type::set_stroke_color &&
                                  cmd.color == color;
                       });
}

void capture_editor(GraphEditorView& editor, const char* name, int width, int height) {
    const char* proof_dir = std::getenv("PULP_NODE_EDITOR_PROOF_DIR");
    if (!proof_dir) return;
    const auto png = pulp::view::render_to_png(editor, width, height, 1.0f);
    REQUIRE_FALSE(png.empty());
    std::ofstream out(std::filesystem::path(proof_dir) / name, std::ios::binary);
    REQUIRE(out.good());
    out.write(reinterpret_cast<const char*>(png.data()),
              static_cast<std::streamsize>(png.size()));
    REQUIRE(out.good());
}

} // namespace

TEST_CASE("GraphEditorView zoom stays anchored and canvas pan preserves node geometry",
          "[view][graph_editor]") {
    SignalGraph graph;
    const auto node = graph.add_gain_node("Gain");
    GraphEditorView editor(graph);
    editor.set_bounds({0, 0, 800, 400});
    editor.set_node_position(node, 100.0f, 50.0f);
    capture_editor(editor, "node-default.png", 800, 400);
    editor.set_canvas_zoom(2.0f, {120.0f, 60.0f});
    REQUIRE(editor.canvas_zoom() == 2.0f);
    REQUIRE(editor.canvas_to_screen({120.0f, 60.0f}) == Point{120.0f, 60.0f});

    editor.pan_canvas(30.0f, 15.0f);
    REQUIRE(editor.canvas_to_screen({100.0f, 50.0f}) == Point{110.0f, 55.0f});
    RecordingCanvas canvas;
    editor.paint(canvas);
    REQUIRE(has_fill_rect(canvas, 100.0f, 50.0f, 160.0f, 80.0f));

    const Point anchor{120.0f, 60.0f};
    const auto anchored_world = editor.screen_to_canvas(anchor);
    MouseEvent wheel;
    wheel.position = anchor;
    wheel.modifiers = kMainModifier;
    wheel.is_wheel = true;
    wheel.scroll_delta_y = -10.0f;
    editor.on_mouse_event(wheel);
    REQUIRE(editor.canvas_zoom() > 2.0f);
    REQUIRE(editor.screen_to_canvas(anchor).x == Catch::Approx(anchored_world.x));
    REQUIRE(editor.screen_to_canvas(anchor).y == Catch::Approx(anchored_world.y));

    GestureEvent pinch;
    pinch.phase = GesturePhase::changed;
    pinch.position = anchor;
    pinch.delta_scale = 0.2f;
    const auto wheel_zoom = editor.canvas_zoom();
    editor.on_gesture_event(pinch);
    REQUIRE(editor.canvas_zoom() > wheel_zoom);
    REQUIRE(editor.screen_to_canvas(anchor).x == Catch::Approx(anchored_world.x));
    REQUIRE(editor.screen_to_canvas(anchor).y == Catch::Approx(anchored_world.y));

    const auto before_pan = editor.canvas_to_screen({100.0f, 50.0f});
    wheel.modifiers = 0;
    wheel.scroll_delta_x = 5.0f;
    wheel.scroll_delta_y = 7.0f;
    editor.on_mouse_event(wheel);
    const auto after_pan = editor.canvas_to_screen({100.0f, 50.0f});
    REQUIRE(after_pan.x == Catch::Approx(before_pan.x - 5.0f));
    REQUIRE(after_pan.y == Catch::Approx(before_pan.y - 7.0f));
    capture_editor(editor, "node-zoom.png", 800, 400);
}

TEST_CASE("GraphEditorView selects and moves several nodes then deletes them",
          "[view][graph_editor]") {
    SignalGraph graph;
    const auto first = graph.add_gain_node("First");
    const auto second = graph.add_gain_node("Second");
    const auto third = graph.add_gain_node("Third");
    GraphEditorView editor(graph);
    editor.set_node_position(first, 10.0f, 10.0f);
    editor.set_node_position(second, 240.0f, 10.0f);
    editor.set_node_position(third, 470.0f, 10.0f);

    editor.on_mouse_down({30.0f, 50.0f});
    editor.on_mouse_up({30.0f, 50.0f});
    editor.on_mouse_event(modifier_event(kModShift));
    editor.on_mouse_down({260.0f, 50.0f});
    editor.on_mouse_up({260.0f, 50.0f});
    REQUIRE(editor.selected_nodes().size() == 2);
    REQUIRE(editor.is_selected(first));
    REQUIRE(editor.is_selected(second));
    REQUIRE_FALSE(editor.is_selected(third));
    editor.set_editor_ink_enabled(true);
    RecordingCanvas selected_picture;
    editor.paint(selected_picture);
    const auto selected_outlines = std::count_if(
        selected_picture.commands().begin(), selected_picture.commands().end(),
        [](const DrawCommand& command) {
            return command.type == DrawCommand::Type::stroke_rect;
        });
    REQUIRE(selected_outlines == 2);
    capture_editor(editor, "node-selected.png", 800, 400);

    REQUIRE(editor.focusable());
    REQUIRE(pulp::view::transfer_input_focus(editor, &editor));
    REQUIRE(editor.has_focus());
    REQUIRE(pulp::view::deliver_key_event(editor, {.key = KeyCode::right}));
    REQUIRE(editor.node_position(first) == Point{11.0f, 10.0f});
    REQUIRE(editor.node_position(second) == Point{241.0f, 10.0f});
    REQUIRE(editor.node_position(third) == Point{470.0f, 10.0f});
    REQUIRE(pulp::view::deliver_key_event(editor, {.key = KeyCode::delete_}));
    REQUIRE(graph.nodes().size() == 1);
    REQUIRE(graph.node(third) != nullptr);
    REQUIRE(editor.selected_nodes().empty());
}

TEST_CASE("GraphEditorView restores keyboard and drag movement with undo",
          "[view][graph_editor]") {
    SignalGraph graph;
    const auto node = graph.add_gain_node("Move");
    GraphEditorView editor(graph);
    editor.set_node_position(node, 10.0f, 10.0f);
    editor.on_mouse_down({30.0f, 50.0f});
    editor.on_mouse_up({30.0f, 50.0f});

    REQUIRE(editor.on_key_event({.key = KeyCode::right}));
    REQUIRE(editor.node_position(node) == Point{11.0f, 10.0f});
    REQUIRE(editor.undo());
    REQUIRE(editor.node_position(graph.nodes().front().id) == Point{10.0f, 10.0f});
    REQUIRE(editor.redo());
    REQUIRE(editor.node_position(graph.nodes().front().id) == Point{11.0f, 10.0f});

    editor.on_mouse_down({30.0f, 50.0f});
    editor.on_mouse_drag({40.0f, 50.0f});
    editor.on_mouse_up({40.0f, 50.0f});
    REQUIRE(editor.node_position(graph.nodes().front().id) == Point{21.0f, 10.0f});
    REQUIRE(editor.undo());
    REQUIRE(editor.node_position(graph.nodes().front().id) == Point{11.0f, 10.0f});
}

TEST_CASE("GraphEditorView cancelled drag restores layout without an undo entry",
          "[view][graph_editor]") {
    SignalGraph graph;
    const auto node = graph.add_gain_node("Move");
    GraphEditorView editor(graph);
    editor.set_bounds({0, 0, 400, 200});
    editor.set_node_position(node, 10.0f, 10.0f);
    REQUIRE_FALSE(editor.can_undo());

    REQUIRE(pulp::view::deliver_mouse_down(editor, &editor, {30.0f, 50.0f}, 0));
    pulp::view::deliver_mouse_drag(editor, &editor, {70.0f, 50.0f}, 0, 1,
                                   pulp::view::PointerType::mouse, 0.5f,
                                   pulp::view::MouseButton::left);
    REQUIRE(editor.node_position(node) == Point{50.0f, 10.0f});
    pulp::view::deliver_mouse_cancel(editor, &editor, {70.0f, 50.0f}, 0, 1,
                                     pulp::view::MouseButton::left);
    REQUIRE(editor.node_position(node) == Point{10.0f, 10.0f});
    REQUIRE_FALSE(editor.can_undo());
}

TEST_CASE("GraphEditorView keyboard commands cancel an active node drag first",
          "[view][graph_editor]") {
    SignalGraph graph;
    const auto node = graph.add_gain_node("Move");
    GraphEditorView editor(graph);
    editor.set_node_position(node, 10.0f, 10.0f);
    editor.on_mouse_down({30.0f, 50.0f});
    editor.on_mouse_drag({70.0f, 50.0f});
    REQUIRE(editor.node_position(node) == Point{50.0f, 10.0f});
    REQUIRE(editor.on_key_event({.key = KeyCode::right}));
    editor.on_mouse_up({70.0f, 50.0f});
    REQUIRE(editor.node_position(node) == Point{11.0f, 10.0f});
    REQUIRE(editor.undo());
    REQUIRE(editor.node_position(graph.nodes().front().id) == Point{10.0f, 10.0f});
    REQUIRE_FALSE(editor.can_undo());
}

TEST_CASE("GraphEditorView public edits cancel a held drag before recording history",
          "[view][graph_editor]") {
    SignalGraph graph;
    GraphEditorView editor(graph);
    REQUIRE(editor.add_gain_node_at({10.0f, 10.0f}, "First") != 0);
    SECTION("add") {
        editor.on_mouse_down({30.0f, 50.0f});
        editor.on_mouse_drag({40.0f, 50.0f});
        REQUIRE(editor.add_gain_node_at({240.0f, 10.0f}, "Second") != 0);
    }
    SECTION("paste") {
        REQUIRE(editor.copy_selection());
        editor.on_mouse_down({30.0f, 50.0f});
        editor.on_mouse_drag({40.0f, 50.0f});
        REQUIRE(editor.paste_at({240.0f, 10.0f}));
    }
    editor.on_mouse_up({40.0f, 50.0f});
    REQUIRE(graph.nodes().size() == 2);
    const auto first = std::find_if(graph.nodes().begin(), graph.nodes().end(),
                                     [](const auto& node) { return node.name == "First"; });
    REQUIRE(first != graph.nodes().end());
    REQUIRE(editor.node_position(first->id) == Point{10.0f, 10.0f});
    REQUIRE(editor.undo());
    REQUIRE(graph.nodes().size() == 1);
    REQUIRE(editor.can_undo());
    REQUIRE(editor.undo());
    REQUIRE(graph.nodes().empty());
    REQUIRE_FALSE(editor.can_undo());
}

TEST_CASE("GraphEditorView records audio and MIDI edges with the same endpoints",
          "[view][graph_editor]") {
    SignalGraph graph;
    graph.add_gain_node("A");
    graph.add_gain_node("B");
    GraphEditorView editor(graph);
    editor.set_node_position(graph.nodes()[0].id, 10.0f, 10.0f);
    editor.set_node_position(graph.nodes()[1].id, 240.0f, 10.0f);
    editor.on_mouse_down(output_port(10.0f));
    editor.on_mouse_up(input_port(240.0f));
    REQUIRE(graph.connections().size() == 1);
    REQUIRE_FALSE(graph.connections().front().midi);
    editor.on_mouse_event(modifier_event(kModAlt));
    editor.on_mouse_down(output_port(10.0f));
    editor.on_mouse_up(input_port(240.0f));
    REQUIRE(graph.connections().size() == 2);
    REQUIRE(graph.connections().back().midi);
    REQUIRE(editor.undo());
    REQUIRE(graph.connections().size() == 1);
    REQUIRE_FALSE(graph.connections().front().midi);
    REQUIRE(editor.redo());
    REQUIRE(graph.connections().size() == 2);
    REQUIRE(std::count_if(graph.connections().begin(), graph.connections().end(),
                          [](const auto& edge) { return edge.midi; }) == 1);
}

TEST_CASE("GraphEditorView restores event binding after refused MIDI history",
          "[view][graph_editor]") {
    SignalGraph graph;
    pulp::host::CustomNodeType type;
    type.type_id = "pulp.test.view-event";
    type.num_input_ports = type.num_output_ports = 1;
    type.process_events = [](auto& out, const auto& in, int frames, const auto&) {
        for (int i = 0; i < frames; ++i)
            out.channel_ptr(0)[i] = in.channel_ptr(0)[i];
    };
    REQUIRE(graph.register_custom_node_type(type));
    const auto producer = graph.add_custom_node(type.type_id, 1, "Producer");
    const auto consumer = graph.add_custom_node(type.type_id, 1, "Consumer");
    REQUIRE(graph.connect(producer, 0, consumer, 0));
    SECTION("direct path") {}
    SECTION("intermediate bridge") {
        const auto bridge = graph.add_custom_node(type.type_id, 1, "Bridge");
        REQUIRE(graph.connect(producer, 0, bridge, 0));
        REQUIRE(graph.connect(bridge, 0, consumer, 0));
    }
    REQUIRE(graph.connect_graph_event({producer, consumer}) ==
            pulp::host::GraphEventBindingResult::Accepted);
    const auto original_nodes = graph.nodes().size();
    const auto original_connections = graph.connections().size();

    GraphEditorView preview(graph);
    const auto original = pulp::host::GraphSerializer::to_saved_document(
        graph, preview.editor_layout());
    REQUIRE_FALSE(original.empty());
    auto mutation = graph.mutation_checkpoint();
    const auto temporary = graph.add_gain_node("History");
    REQUIRE(temporary != 0);
    preview.set_node_position(temporary, 700.0f, 100.0f);
    const auto with_gain = pulp::host::GraphSerializer::to_saved_document(
        graph, preview.editor_layout());
    REQUIRE_FALSE(with_gain.empty());
    REQUIRE(graph.remove_node(temporary));
    mutation.rollback();

    const auto budget = original.size() + with_gain.size() + std::string("add node").size() + 32;
    GraphEditorView editor(graph, budget);
    REQUIRE(editor.add_gain_node_at({700.0f, 100.0f}, "History") != 0);
    const auto stable = pulp::host::GraphSerializer::to_saved_document(
        graph, editor.editor_layout());
    REQUIRE(graph.connections().size() == original_connections);
    const auto event_before = graph.graph_event_edge();
    REQUIRE(event_before.has_value());

    editor.on_mouse_event(modifier_event(kModAlt));
    editor.on_mouse_down(output_port(40.0f, 40.0f));
    editor.on_mouse_up(input_port(260.0f, 40.0f));
    REQUIRE(graph.connections().size() == original_connections);
    REQUIRE(std::none_of(graph.connections().begin(), graph.connections().end(),
                         [](const auto& edge) { return edge.midi; }));
    const auto event_after = graph.graph_event_edge();
    REQUIRE(event_after.has_value());
    REQUIRE(event_after->producer == event_before->producer);
    REQUIRE(event_after->consumer == event_before->consumer);
    const auto unchanged = pulp::host::diff_graph_documents(
        stable, pulp::host::GraphSerializer::to_saved_document(graph, editor.editor_layout()));
    REQUIRE(unchanged.ok());
    REQUIRE(unchanged.equal());
    REQUIRE(unchanged.layout_changed.empty());
    REQUIRE(editor.can_undo());
    REQUIRE(editor.undo());
    REQUIRE(graph.nodes().size() == original_nodes);
    REQUIRE(graph.connections().size() == original_connections);
    REQUIRE(graph.graph_event_edge().has_value());
    REQUIRE_FALSE(editor.can_undo());
}

TEST_CASE("GraphEditorView Alt adds MIDI on a bound Custom path with undo",
          "[view][graph_editor]") {
    SignalGraph graph;
    pulp::host::CustomNodeType type;
    type.type_id = "pulp.test.view-event";
    type.num_input_ports = type.num_output_ports = 1;
    type.process_events = [](auto& out, const auto& in, int frames, const auto&) {
        for (int i = 0; i < frames; ++i)
            out.channel_ptr(0)[i] = in.channel_ptr(0)[i];
    };
    REQUIRE(graph.register_custom_node_type(type));
    const auto producer = graph.add_custom_node(type.type_id, 1, "Producer");
    const auto consumer = graph.add_custom_node(type.type_id, 1, "Consumer");
    REQUIRE(graph.connect(producer, 0, consumer, 0));
    REQUIRE(graph.connect_graph_event({producer, consumer}) ==
            pulp::host::GraphEventBindingResult::Accepted);
    GraphEditorView editor(graph);
    REQUIRE(editor.add_gain_node_at({700.0f, 100.0f}, "History") != 0);
    editor.on_mouse_event(modifier_event(kModAlt));
    editor.on_mouse_down(output_port(40.0f, 40.0f));
    editor.on_mouse_up(input_port(260.0f, 40.0f));
    REQUIRE(graph.connections().size() == 2);
    REQUIRE(std::count_if(graph.connections().begin(), graph.connections().end(),
                          [](const auto& edge) { return edge.midi; }) == 1);
    REQUIRE(graph.graph_event_edge().has_value());
    REQUIRE(editor.undo());
    REQUIRE(graph.connections().size() == 1);
    REQUIRE_FALSE(graph.connections().front().midi);
    REQUIRE(graph.graph_event_edge().has_value());
    REQUIRE(editor.undo());
    REQUIRE(graph.nodes().size() == 2);
    REQUIRE_FALSE(editor.can_undo());
}

TEST_CASE("GraphEditorView connection ink is opt in for wire and drag preview",
          "[view][graph_editor]") {
    SignalGraph graph;
    const auto first = graph.add_gain_node("First");
    const auto second = graph.add_gain_node("Second");
    REQUIRE(graph.connect(first, 0, second, 0));
    GraphEditorView editor(graph);
    editor.set_node_position(first, 10.0f, 10.0f);
    editor.set_node_position(second, 240.0f, 10.0f);
    const auto count_ink = [&](RecordingCanvas& picture) {
        editor.paint(picture);
        return std::count_if(picture.commands().begin(), picture.commands().end(),
                             [](const DrawCommand& command) {
                                 return command.type == DrawCommand::Type::stroke_current_path;
                             });
    };
    RecordingCanvas legacy;
    REQUIRE(count_ink(legacy) == 0);
    editor.set_editor_ink_enabled(true);
    RecordingCanvas wired;
    REQUIRE(count_ink(wired) == 1);
    editor.on_mouse_down(output_port(10.0f));
    editor.on_mouse_drag({200.0f, 100.0f});
    RecordingCanvas dragging;
    REQUIRE(count_ink(dragging) == 2);
    editor.on_mouse_cancel({200.0f, 100.0f});
}

TEST_CASE("GraphEditorView retains unrelated groups through layout undo and redo",
          "[view][graph_editor]") {
    SignalGraph graph;
    const auto first = graph.add_gain_node("First");
    const auto second = graph.add_gain_node("Second");
    const auto moving = graph.add_gain_node("Moving");
    GraphEditorView editor(graph);
    editor.set_node_position(first, 10.0f, 10.0f);
    editor.set_node_position(second, 240.0f, 10.0f);
    editor.set_node_position(moving, 470.0f, 10.0f);
    editor.on_mouse_down({30.0f, 50.0f});
    editor.on_mouse_up({30.0f, 50.0f});
    editor.on_mouse_event(modifier_event(kModShift));
    editor.on_mouse_down({260.0f, 50.0f});
    editor.on_mouse_up({260.0f, 50.0f});
    REQUIRE(editor.create_group("Unchanged") != 0);
    editor.on_mouse_event(modifier_event(0));
    editor.on_mouse_down({490.0f, 50.0f});
    editor.on_mouse_up({490.0f, 50.0f});
    REQUIRE(editor.on_key_event({.key = KeyCode::right}));
    REQUIRE(editor.undo());
    REQUIRE(editor.group_count() == 1);
    RecordingCanvas undo_picture;
    editor.paint(undo_picture);
    REQUIRE(has_text(undo_picture, "Unchanged"));
    REQUIRE(editor.redo());
    REQUIRE(editor.group_count() == 1);
    RecordingCanvas redo_picture;
    editor.paint(redo_picture);
    REQUIRE(has_text(redo_picture, "Unchanged"));
}

TEST_CASE("GraphEditorView refuses a partial delete after external node removal",
          "[view][graph_editor]") {
    SignalGraph graph;
    const auto first = graph.add_gain_node("First");
    const auto second = graph.add_gain_node("Second");
    GraphEditorView editor(graph);
    editor.set_node_position(first, 10.0f, 10.0f);
    editor.set_node_position(second, 240.0f, 10.0f);
    editor.on_mouse_down({30.0f, 50.0f});
    editor.on_mouse_up({30.0f, 50.0f});
    editor.on_mouse_event(modifier_event(kModShift));
    editor.on_mouse_down({260.0f, 50.0f});
    editor.on_mouse_up({260.0f, 50.0f});
    REQUIRE(editor.selected_nodes().size() == 2);
    REQUIRE(graph.remove_node(second));

    REQUIRE_FALSE(editor.on_key_event({.key = KeyCode::delete_}));
    REQUIRE(graph.nodes().size() == 1);
    REQUIRE(graph.node(first) != nullptr);
    REQUIRE(editor.node_position(first) == Point{10.0f, 10.0f});
    REQUIRE(editor.selected_nodes().size() == 2);
    REQUIRE_FALSE(editor.can_undo());
}

TEST_CASE("GraphEditorView preserves undo safety for unresolved graph nodes",
          "[view][graph_editor]") {
    SignalGraph graph;
    const auto gain = graph.add_gain_node("Gain");
    pulp::host::NodeId unresolved = 0;
    SECTION("custom node") {
        unresolved = graph.add_unresolved_custom_node("pulp.test.absent", 2, 1, 1,
                                                     "Absent");
    }
    SECTION("plugin node") {
        pulp::host::PluginInfo info;
        info.name = "Unavailable";
        info.unique_id = "test:unavailable:1";
        info.format = pulp::host::PluginFormat::VST3;
        unresolved = graph.add_unresolved_plugin_node(info, 1, 1, "Unavailable");
    }
    REQUIRE(unresolved != 0);
    GraphEditorView editor(graph);
    editor.set_node_position(gain, 10.0f, 10.0f);
    editor.set_node_position(unresolved, 240.0f, 10.0f);
    editor.on_mouse_down({30.0f, 50.0f});
    editor.on_mouse_up({30.0f, 50.0f});
    editor.on_mouse_event(modifier_event(kModShift));
    editor.on_mouse_down({260.0f, 50.0f});
    editor.on_mouse_up({260.0f, 50.0f});
    REQUIRE(editor.create_group("Keep") != 0);
    REQUIRE_FALSE(editor.on_key_event({.key = KeyCode::delete_}));
    REQUIRE(graph.nodes().size() == 2);
    REQUIRE(graph.node(gain) != nullptr);
    REQUIRE(graph.node(unresolved) != nullptr);
    REQUIRE(editor.selected_nodes().size() == 2);
    REQUIRE(editor.group_count() == 1);
    REQUIRE_FALSE(editor.can_undo());
}

TEST_CASE("GraphEditorView saves a ten node patch after full undo and redo",
          "[view][graph_editor]") {
    SignalGraph graph;
    const auto discarded = graph.add_gain_node("Discarded");
    REQUIRE(graph.remove_node(discarded));
    GraphEditorView editor(graph);
    editor.set_bounds({0, 0, 2400, 400});
    editor.set_editor_ink_enabled(true);
    std::vector<Point> locations;
    for (int i = 0; i < 10; ++i) {
        const Point position{30.0f + i * 240.0f,
                             60.0f + (i % 2) * 140.0f};
        const auto id = editor.add_gain_node_at(position, "Gain " + std::to_string(i));
        REQUIRE(id != 0);
        locations.push_back(position);
    }
    REQUIRE(graph.nodes().size() == 10);
    for (int i = 0; i < 9; ++i) {
        editor.on_mouse_down(output_port(locations[i].x, locations[i].y));
        editor.on_mouse_up(input_port(locations[i + 1].x, locations[i + 1].y));
        REQUIRE(graph.connections().size() == static_cast<std::size_t>(i + 1));
    }
    RecordingCanvas wires;
    editor.paint(wires);
    REQUIRE(std::count_if(wires.commands().begin(), wires.commands().end(),
                          [](const DrawCommand& command) {
                              return command.type == DrawCommand::Type::stroke_current_path;
                          }) == 9);
    Point curve_start{};
    int checked_curves = 0;
    for (const auto& command : wires.commands()) {
        if (command.type == DrawCommand::Type::move_to)
            curve_start = {command.f[0], command.f[1]};
        if (command.type != DrawCommand::Type::cubic_to) continue;
        const float left = 190.0f + checked_curves * 240.0f;
        const float right = left + 80.0f;
        for (int step = 0; step <= 100; ++step) {
            const float t = step / 100.0f, u = 1.0f - t;
            const float x = u*u*u*curve_start.x + 3*u*u*t*command.f[0] +
                            3*u*t*t*command.f[2] + t*t*t*command.f[4];
            const float y = u*u*u*curve_start.y + 3*u*u*t*command.f[1] +
                            3*u*t*t*command.f[3] + t*t*t*command.f[5];
            REQUIRE(x >= left);
            REQUIRE(x <= right);
            REQUIRE(y >= 0.0f);
            REQUIRE(y <= 400.0f);
        }
        ++checked_curves;
    }
    REQUIRE(checked_curves == 9);
    editor.on_mouse_down({2390.0f, 390.0f});
    editor.on_mouse_up({2390.0f, 390.0f});
    REQUIRE(editor.selected_nodes().empty());
    const char* proof_dir = std::getenv("PULP_NODE_EDITOR_PROOF_DIR");
    const auto output_dir = proof_dir ? std::filesystem::path(proof_dir)
                                  : pulp::test::make_unique_temp_dir("pulp-node-editor");
    const auto before_path = output_dir / "ten-before.pulpgraph";
    const auto after_path = output_dir / "ten-after.pulpgraph";
    capture_editor(editor, "ten-before.png", 2400, 400);
    REQUIRE(pulp::host::GraphSerializer::to_saved_file(graph, before_path,
                                                       editor.editor_layout()).ok);
    REQUIRE(graph.connections().size() == 9);
    for (int i = 0; i < 19; ++i) REQUIRE(editor.undo());
    REQUIRE(graph.nodes().empty());
    REQUIRE(graph.connections().empty());
    REQUIRE_FALSE(editor.can_undo());
    for (int i = 0; i < 19; ++i) REQUIRE(editor.redo());
    REQUIRE(graph.nodes().size() == 10);
    REQUIRE(graph.connections().size() == 9);
    REQUIRE_FALSE(editor.can_redo());
    for (int i = 0; i < 10; ++i) {
        const auto name = "Gain " + std::to_string(i);
        const auto node = std::find_if(graph.nodes().begin(), graph.nodes().end(),
                                       [&](const auto& candidate) { return candidate.name == name; });
        REQUIRE(node != graph.nodes().end());
        REQUIRE(editor.node_position(node->id) == locations[i]);
    }
    capture_editor(editor, "ten-after.png", 2400, 400);
    REQUIRE(pulp::host::GraphSerializer::to_saved_file(graph, after_path,
                                                       editor.editor_layout()).ok);
    const auto read_file = [](const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        REQUIRE(input.good());
        return std::string(std::istreambuf_iterator<char>(input),
                           std::istreambuf_iterator<char>());
    };
    const auto saved = read_file(before_path);
    const auto restored = read_file(after_path);
    const auto comparison = pulp::host::diff_graph_documents(saved, restored);
    REQUIRE(comparison.ok());
    REQUIRE(comparison.equal());
    REQUIRE(comparison.layout_changed.empty());
    if (!proof_dir) {
        std::filesystem::remove(before_path);
        std::filesystem::remove(after_path);
        std::filesystem::remove(output_dir);
    }
}

TEST_CASE("GraphEditorView copies selected nodes and shows groups in its overview",
          "[view][graph_editor]") {
    SignalGraph graph;
    const auto first = graph.add_gain_node("First");
    const auto second = graph.add_gain_node("Second");
    REQUIRE(graph.connect(first, 0, second, 0));
    GraphEditorView editor(graph);
    editor.set_bounds({0, 0, 800, 400});
    editor.set_node_position(first, 10.0f, 70.0f);
    editor.set_node_position(second, 240.0f, 70.0f);

    editor.on_mouse_down({30.0f, 110.0f});
    editor.on_mouse_up({30.0f, 110.0f});
    editor.on_mouse_event(modifier_event(kModShift));
    editor.on_mouse_down({260.0f, 110.0f});
    editor.on_mouse_up({260.0f, 110.0f});
    REQUIRE(editor.selected_nodes().size() == 2);
    const auto group = editor.create_group("Pair");
    REQUIRE(group != 0);
    editor.set_overview_visible(true);
    editor.set_editor_ink_enabled(true);

    RecordingCanvas picture;
    editor.paint(picture);
    REQUIRE(has_text(picture, "Pair"));
    REQUIRE(has_fill_rect(picture, 630.0f, 290.0f, 160.0f, 100.0f));
    REQUIRE(std::any_of(picture.commands().begin(), picture.commands().end(),
                        [](const DrawCommand& cmd) {
                            return cmd.type == DrawCommand::Type::fill_text &&
                                   cmd.text == "Pair" && cmd.f[1] > 0.0f;
                        }));
    REQUIRE(std::any_of(picture.commands().begin(), picture.commands().end(),
                        [](const DrawCommand& cmd) {
                            return cmd.type == DrawCommand::Type::stroke_current_path;
                        }));
    REQUIRE(std::count_if(picture.commands().begin(), picture.commands().end(),
                          [](const DrawCommand& cmd) {
                              return cmd.type == DrawCommand::Type::stroke_rect;
                          }) >= 3);
    capture_editor(editor, "group-overview.png", 800, 400);
    editor.on_mouse_down({710.0f, 340.0f});
    REQUIRE(editor.canvas_to_screen({10.0f, 70.0f}).x != 10.0f);

    REQUIRE(editor.copy_selection());
    REQUIRE(editor.paste_at({500.0f, 200.0f}));
    REQUIRE(graph.nodes().size() == 4);
    REQUIRE(graph.connections().size() == 2);
    REQUIRE(editor.selected_nodes().size() == 2);
    REQUIRE(editor.create_group("Copies") != 0);
    REQUIRE(editor.group_count() == 2);
    REQUIRE(editor.on_key_event({.key = KeyCode::delete_}));
    REQUIRE(graph.nodes().size() == 2);
    REQUIRE(graph.connections().size() == 1);
    REQUIRE(editor.group_count() == 1);
    REQUIRE(editor.ungroup(group));
    REQUIRE(editor.group_count() == 0);
}

TEST_CASE("GraphEditorView keeps the overview viewport inside the map while panning",
          "[view][graph_editor]") {
    SignalGraph graph;
    graph.add_gain_node("Gain");
    GraphEditorView editor(graph);
    editor.set_bounds({0, 0, 800, 400});
    editor.set_overview_visible(true);
    const auto check_viewport = [&](bool expected) {
        RecordingCanvas picture;
        editor.paint(picture);
        bool gold = false;
        int strokes = 0;
        for (const auto& cmd : picture.commands()) {
            if (cmd.type == DrawCommand::Type::set_stroke_color)
                gold = cmd.color.r == 0.95f && cmd.color.g == 0.85f;
            if (gold && cmd.type == DrawCommand::Type::stroke_rect) {
                ++strokes;
                REQUIRE(cmd.f[0] >= 631.0f);
                REQUIRE(cmd.f[1] >= 291.0f);
                REQUIRE(cmd.f[0] + cmd.f[2] <= 789.0f);
                REQUIRE(cmd.f[1] + cmd.f[3] <= 389.0f);
            }
        }
        REQUIRE((strokes == 1) == expected);
    };
    check_viewport(true);
    editor.pan_canvas(250.0f, 100.0f);
    check_viewport(true);
    editor.pan_canvas(10000.0f, 10000.0f);
    check_viewport(false);
}

TEST_CASE("GraphEditorView paints graph nodes connections and drag ghost",
          "[view][graph_editor][issue-493]") {
    SignalGraph graph;
    const auto input = graph.add_input_node(1, "Input");
    const auto output = graph.add_output_node(1, "Output");
    REQUIRE(graph.connect(input, 0, output, 0));

    GraphEditorView editor(graph);
    editor.set_node_position(input, 10.0f, 10.0f);
    editor.set_node_position(output, 240.0f, 10.0f);

    RecordingCanvas canvas;
    editor.paint(canvas);
    REQUIRE(canvas.count(DrawCommand::Type::fill_text) == 2);
    REQUIRE(canvas.count(DrawCommand::Type::fill_circle) == 2);
    REQUIRE(canvas.count(DrawCommand::Type::begin_path) == 1);
    REQUIRE(canvas.count(DrawCommand::Type::cubic_to) == 1);

    editor.on_mouse_down(output_port(10.0f));
    editor.on_mouse_drag({200.0f, 80.0f});

    RecordingCanvas drag_canvas;
    editor.paint(drag_canvas);
    REQUIRE(drag_canvas.count(DrawCommand::Type::cubic_to) == 2);
}

TEST_CASE("GraphEditorView auto layout preserves positions and paints unnamed ports",
          "[view][graph_editor][issue-493]") {
    SignalGraph graph;
    const auto unnamed_input = graph.add_input_node(2, "");
    graph.add_output_node(2, "Output");

    GraphEditorView editor(graph);
    editor.set_node_position(unnamed_input, 100.0f, 20.0f);
    graph.add_gain_node("Gain");
    editor.auto_layout();

    RecordingCanvas canvas;
    editor.paint(canvas);

    REQUIRE(has_fill_rect(canvas, 100.0f, 20.0f, 160.0f, 80.0f));
    REQUIRE(has_fill_rect(canvas, 260.0f, 40.0f, 160.0f, 80.0f));
    REQUIRE(has_fill_rect(canvas, 480.0f, 40.0f, 160.0f, 80.0f));
    REQUIRE(has_text(canvas, "(unnamed)"));
    REQUIRE(has_text(canvas, "Output"));
    REQUIRE(has_text(canvas, "Gain"));
    REQUIRE(canvas.count(DrawCommand::Type::fill_circle) == 8);
}

TEST_CASE("GraphEditorView paints feedback and midi edge colors",
          "[view][graph_editor][issue-493]") {
    SignalGraph feedback_graph;
    const auto feedback_input = feedback_graph.add_input_node(1, "Input");
    const auto feedback_output = feedback_graph.add_output_node(1, "Output");
    REQUIRE(feedback_graph.connect_feedback(feedback_input, 0, feedback_output, 0));

    GraphEditorView feedback(feedback_graph);
    feedback.set_node_position(feedback_input, 10.0f, 10.0f);
    feedback.set_node_position(feedback_output, 240.0f, 10.0f);

    RecordingCanvas feedback_canvas;
    feedback.paint(feedback_canvas);
    REQUIRE(has_stroke_color(feedback_canvas, {0.95f, 0.40f, 0.40f, 1.0f}));

    SignalGraph midi_graph;
    const auto midi_in = midi_graph.add_midi_input_node("Keys");
    const auto midi_out = midi_graph.add_midi_output_node("Sink");
    REQUIRE(midi_graph.connect_midi(midi_in, midi_out));

    GraphEditorView midi(midi_graph);
    midi.set_node_position(midi_in, 10.0f, 10.0f);
    midi.set_node_position(midi_out, 240.0f, 10.0f);

    RecordingCanvas midi_canvas;
    midi.paint(midi_canvas);
    REQUIRE(has_stroke_color(midi_canvas, {0.30f, 0.85f, 0.45f, 1.0f}));
}

TEST_CASE("GraphEditorView drag connects output to input and reverse",
          "[view][graph_editor][issue-493]") {
    SignalGraph forward_graph;
    const auto forward_input = forward_graph.add_input_node(1, "Input");
    const auto forward_output = forward_graph.add_output_node(1, "Output");
    GraphEditorView forward(forward_graph);
    forward.set_node_position(forward_input, 10.0f, 10.0f);
    forward.set_node_position(forward_output, 240.0f, 10.0f);

    forward.on_mouse_down(output_port(10.0f));
    forward.on_mouse_up(input_port(240.0f));
    REQUIRE(forward_graph.connections().size() == 1);
    REQUIRE(forward_graph.connections()[0].source_node == forward_input);
    REQUIRE(forward_graph.connections()[0].dest_node == forward_output);
    REQUIRE_FALSE(forward_graph.connections()[0].feedback);
    REQUIRE_FALSE(forward_graph.connections()[0].midi);

    SignalGraph reverse_graph;
    const auto reverse_input = reverse_graph.add_input_node(1, "Input");
    const auto reverse_output = reverse_graph.add_output_node(1, "Output");
    GraphEditorView reverse(reverse_graph);
    reverse.set_node_position(reverse_input, 10.0f, 10.0f);
    reverse.set_node_position(reverse_output, 240.0f, 10.0f);

    reverse.on_mouse_down(input_port(240.0f));
    reverse.on_mouse_up(output_port(10.0f));
    REQUIRE(reverse_graph.connections().size() == 1);
    REQUIRE(reverse_graph.connections()[0].source_node == reverse_input);
    REQUIRE(reverse_graph.connections()[0].dest_node == reverse_output);
}

TEST_CASE("GraphEditorView modifier drags create feedback and midi edges",
          "[view][graph_editor][issue-493]") {
    SignalGraph feedback_graph;
    const auto feedback_input = feedback_graph.add_input_node(1, "Input");
    const auto feedback_output = feedback_graph.add_output_node(1, "Output");
    GraphEditorView feedback(feedback_graph);
    feedback.set_node_position(feedback_input, 10.0f, 10.0f);
    feedback.set_node_position(feedback_output, 240.0f, 10.0f);

    feedback.on_mouse_down(output_port(10.0f));
    feedback.on_mouse_event(modifier_event(kModShift));
    feedback.on_mouse_up(input_port(240.0f));
    REQUIRE(feedback_graph.connections().size() == 1);
    REQUIRE(feedback_graph.connections()[0].feedback);
    REQUIRE_FALSE(feedback_graph.connections()[0].midi);

    SignalGraph midi_graph;
    const auto midi_in = midi_graph.add_midi_input_node("Keys");
    const auto midi_out = midi_graph.add_midi_output_node("Sink");
    GraphEditorView midi(midi_graph);
    midi.set_node_position(midi_in, 10.0f, 10.0f);
    midi.set_node_position(midi_out, 240.0f, 10.0f);

    midi.on_mouse_down(output_port(10.0f));
    midi.on_mouse_event(modifier_event(kModAlt));
    midi.on_mouse_up(input_port(240.0f));
    REQUIRE(midi_graph.connections().size() == 1);
    REQUIRE(midi_graph.connections()[0].midi);
    REQUIRE_FALSE(midi_graph.connections()[0].feedback);
}

TEST_CASE("GraphEditorView reverse modifier drags create feedback and midi edges",
          "[view][graph_editor][issue-655]") {
    SignalGraph feedback_graph;
    const auto feedback_input = feedback_graph.add_input_node(1, "Input");
    const auto feedback_output = feedback_graph.add_output_node(1, "Output");
    GraphEditorView feedback(feedback_graph);
    feedback.set_node_position(feedback_input, 10.0f, 10.0f);
    feedback.set_node_position(feedback_output, 240.0f, 10.0f);

    feedback.on_mouse_down(input_port(240.0f));
    feedback.on_mouse_event(modifier_event(kModShift));
    feedback.on_mouse_up(output_port(10.0f));
    REQUIRE(feedback_graph.connections().size() == 1);
    REQUIRE(feedback_graph.connections()[0].feedback);

    SignalGraph midi_graph;
    const auto midi_in = midi_graph.add_midi_input_node("Keys");
    const auto midi_out = midi_graph.add_midi_output_node("Sink");
    GraphEditorView midi(midi_graph);
    midi.set_node_position(midi_in, 10.0f, 10.0f);
    midi.set_node_position(midi_out, 240.0f, 10.0f);

    midi.on_mouse_down(input_port(240.0f));
    midi.on_mouse_event(modifier_event(kModAlt));
    midi.on_mouse_up(output_port(10.0f));
    REQUIRE(midi_graph.connections().size() == 1);
    REQUIRE(midi_graph.connections()[0].midi);
}

TEST_CASE("GraphEditorView selection and miss handling are stable",
          "[view][graph_editor][issue-493]") {
    SignalGraph graph;
    const auto input = graph.add_input_node(1, "Input");
    const auto output = graph.add_output_node(1, "Output");

    GraphEditorView editor(graph);
    editor.set_node_position(input, 10.0f, 10.0f);
    editor.set_node_position(output, 240.0f, 10.0f);

    editor.on_mouse_down({20.0f, 20.0f});
    RecordingCanvas selected_canvas;
    editor.paint(selected_canvas);
    REQUIRE(selected_canvas.count(DrawCommand::Type::set_stroke_color) >= 2);

    editor.on_mouse_down({900.0f, 900.0f});
    editor.on_mouse_drag({1000.0f, 1000.0f});
    editor.on_mouse_up({1000.0f, 1000.0f});
    REQUIRE(graph.connections().empty());
}

TEST_CASE("GraphEditorView paints unnamed nodes and clears drag ghost after miss",
          "[view][graph_editor][issue-655]") {
    SignalGraph graph;
    const auto input = graph.add_input_node(1, "");
    const auto output = graph.add_output_node(1, "Output");

    GraphEditorView editor(graph);
    editor.set_node_position(input, 10.0f, 10.0f);
    editor.set_node_position(output, 240.0f, 10.0f);

    RecordingCanvas initial;
    editor.paint(initial);
    REQUIRE(has_text(initial, "(unnamed)"));

    editor.on_mouse_down(output_port(10.0f));
    editor.on_mouse_drag({180.0f, 90.0f});
    RecordingCanvas dragging;
    editor.paint(dragging);
    REQUIRE(dragging.count(DrawCommand::Type::cubic_to) == 1);

    editor.on_mouse_up({900.0f, 900.0f});
    REQUIRE(graph.connections().empty());

    RecordingCanvas released;
    editor.paint(released);
    REQUIRE(released.count(DrawCommand::Type::cubic_to) == 0);
}
