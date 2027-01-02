#pragma once

// GraphEditorView — canvas-based node editor on top of pulp::canvas.
//
// Renders a SignalGraph as a draggable, connectable node graph. Drag-to-
// connect creates audio / MIDI / automation / feedback edges (modifier keys
// distinguish the variants). Live-patchable: every connection mutation
// invalidates the SignalGraph's CompiledGraph snapshot, so the audio thread
// transitions through one block of silence and back without tearing.
//
// iOS skip: pulp::host is not linked on iOS (App Store policy disallows
// dlopen of third-party plugins). `__has_include` short-circuits the entire
// declaration on platforms where the host headers are not on the include
// path — downstream code that conditionally instantiates GraphEditorView
// must mirror the same guard.
//
// GraphEditorView is an opt-in host-backed widget, not part of the view-only
// link surface. Desktop consumers that instantiate it must link both
// `pulp::view` and `pulp::view-graph-editor`.

#if defined(__has_include) && __has_include(<pulp/host/signal_graph.hpp>)
#define PULP_VIEW_HAS_GRAPH_EDITOR_VIEW 1

#include <functional>
#include <cstddef>
#include <memory>
#include <optional>
#include <set>
#include <vector>
#include <pulp/canvas/canvas.hpp>
#include <pulp/host/signal_graph.hpp>
#include <pulp/host/graph_history.hpp>
#include <pulp/view/hosted_editor_attachment.hpp>
#include <pulp/view/view.hpp>
#include <string>
#include <unordered_map>

namespace pulp::view::widgets {

class GraphEditorView : public View {
  public:
    explicit GraphEditorView(host::SignalGraph& graph)
        : GraphEditorView(graph, host::GraphEditHistory::default_byte_budget) {}

    /// Bound retained undo documents for this editor instance.
    GraphEditorView(host::SignalGraph& graph, std::size_t history_byte_budget)
        : graph_(graph), history_(host::GraphEditHistory::default_capacity, history_byte_budget) {
        set_focusable(true);
        auto_layout();
    }

    // Position a node manually (by default add_*_node positions are auto-
    // assigned in a grid). Persist positions in your own StateTree if you
    // want them to survive save/load.
    void set_node_position(host::NodeId id, float x, float y) {
        positions_[id] = {x, y};
        request_repaint();
    }
    Point node_position(host::NodeId id) const {
        auto p = node_origin_(id);
        return {p.x, p.y};
    }

    Point canvas_to_screen(Point p) const {
        return {p.x * canvas_zoom_ + canvas_pan_.x, p.y * canvas_zoom_ + canvas_pan_.y};
    }
    Point screen_to_canvas(Point p) const {
        return {(p.x - canvas_pan_.x) / canvas_zoom_, (p.y - canvas_pan_.y) / canvas_zoom_};
    }
    float canvas_zoom() const {
        return canvas_zoom_;
    }
    void set_canvas_zoom(float zoom, Point screen_anchor);
    void pan_canvas(float dx, float dy);
    const std::set<host::NodeId>& selected_nodes() const {
        return selected_nodes_;
    }
    bool is_selected(host::NodeId id) const {
        return selected_nodes_.contains(id);
    }
    host::GraphEditorLayout editor_layout() const;
    host::NodeId add_gain_node_at(Point canvas_position, std::string name = "Gain");
    bool undo() {
        return step_history_(false);
    }
    bool redo() {
        return step_history_(true);
    }
    bool can_undo() const {
        return history_.can_undo();
    }
    bool can_redo() const {
        return history_.can_redo();
    }
    bool copy_selection();
    bool paste_at(Point canvas_position);
    unsigned create_group(std::string title);
    bool ungroup(unsigned id);
    std::size_t group_count() const {
        return groups_.size();
    }
    void set_overview_visible(bool visible) {
        overview_visible_ = visible;
        request_repaint();
    }
    bool overview_visible() const {
        return overview_visible_;
    }
    /// Draw connection paths and selected-node outlines. Off by default to
    /// preserve the existing graph editor picture for current consumers.
    void set_editor_ink_enabled(bool enabled) {
        editor_ink_enabled_ = enabled;
        request_repaint();
    }

    // Recompute auto-layout. Called from the constructor; call again after
    // adding/removing nodes if you don't want to set_node_position manually.
    void auto_layout();

    void paint(canvas::Canvas& c) override;

    // Use the dispatched legacy mouse callbacks (down/up/drag) so press
    // and release each get their own entry point — on_mouse_event would
    // require disambiguating press/release/drag from MouseEvent::is_down,
    // which platforms set inconsistently during in-flight drags.
    void on_mouse_down(Point pos) override;
    void on_mouse_drag(Point pos) override;
    void on_mouse_up(Point pos) override;
    void on_mouse_cancel(Point pos) override;

    // Modifier-key state for the next on_mouse_up: the legacy down/up
    // callbacks pass only Point, so we capture modifiers via on_mouse_event
    // (which fires before the dispatch to legacy handlers) and consume
    // them in on_mouse_up to pick the connect variant.
    void on_mouse_event(const MouseEvent& ev) override;
    void on_gesture_event(const GestureEvent& ev) override;
    bool on_key_event(const KeyEvent& ev) override;
    bool wants_mouse_input() const override {
        return true;
    }

    enum class EdgeKind { Audio, Midi, Automation, Feedback };

    // ── Hosted plugin editors ───────────────────────────────────────
    // Open a node's plugin editor, embedded via EditorAttachment. The provider
    // supplies the WindowHost the editor attaches into — e.g. a floating editor
    // window the app owns. Without a provider, or for a node with no plugin /
    // no embeddable editor on this platform, open_node_editor() is a no-op that
    // returns false. The attachment co-owns the node's PluginSlot, so an open
    // editor stays valid even if the node is removed from the graph.
    void set_editor_host_provider(std::function<WindowHost*(host::NodeId)> provider) {
        editor_host_provider_ = std::move(provider);
    }

    /// Open the editor for `id` (no-op if already open). Returns true if an
    /// editor is attached for the node afterwards.
    bool open_node_editor(host::NodeId id);

    /// Close the editor for `id`, detaching and destroying it. No-op if none.
    void close_node_editor(host::NodeId id);

    /// Whether an editor is currently open for `id`.
    bool is_editor_open(host::NodeId id) const {
        return open_editors_.find(id) != open_editors_.end();
    }

  private:
    struct Pos {
        float x, y;
    };

    static constexpr float kNodeWidth = 160.0f;
    static constexpr float kNodeHeight = 80.0f;
    static constexpr float kPortRadius = 6.0f;
    static constexpr float kPortSpacing = 18.0f;
    static constexpr float kCornerRadius = 8.0f;

    // ── Geometry helpers ────────────────────────────────────────────
    Pos node_origin_(host::NodeId id) const;
    Pos input_port_pos_(host::NodeId id, int port) const;
    Pos output_port_pos_(host::NodeId id, int port) const;
    bool hit_node_(float mx, float my, host::NodeId& out_id) const;
    bool hit_input_port_(float mx, float my, host::NodeId& out_id, int& out_port) const;
    bool hit_output_port_(float mx, float my, host::NodeId& out_id, int& out_port) const;

    void paint_node_(canvas::Canvas& c, const host::GraphNode& n);
    void paint_connection_(canvas::Canvas& c, const host::Connection& conn);
    void paint_ghost_(canvas::Canvas& c);
    void paint_groups_(canvas::Canvas& c);
    void paint_overview_(canvas::Canvas& c);
    Rect overview_rect_() const;
    Rect graph_bounds_() const;
    void cancel_interaction_();
    host::GraphEditCheckpoint checkpoint_(bool verify = false) const;
    bool record_(host::GraphEditCheckpoint before, const char* label);
    bool step_history_(bool forward);
    void remap_(const std::unordered_map<host::NodeId, std::string>& before,
                const std::unordered_map<std::string, host::NodeId>& after,
                const host::GraphEditorLayout& layout);

    // ── State ───────────────────────────────────────────────────────
    host::SignalGraph& graph_;
    std::unordered_map<host::NodeId, Pos> positions_;
    Point canvas_pan_{0, 0};
    float canvas_zoom_ = 1.0f;
    float gesture_cumulative_scale_ = 1.0f;
    bool panning_ = false;
    Point pan_before_{0, 0};
    bool dragging_nodes_ = false;
    Point drag_last_world_{0, 0};

    // Drag-to-connect state.
    bool dragging_ = false;
    host::NodeId drag_src_node_ = 0;
    int drag_src_port_ = -1;
    bool drag_src_is_output_ = true;
    Pos drag_cursor_{0, 0};

    // Selection and edit history.
    std::set<host::NodeId> selected_nodes_;
    host::GraphEditHistory history_;
    std::optional<host::GraphEditCheckpoint> drag_checkpoint_;
    std::unordered_map<host::NodeId, Pos> drag_positions_before_;
    struct CopiedNode {
        host::NodeType type;
        std::string name;
        Point position;
        int channels;
        float gain;
    };
    struct CopiedEdge {
        std::size_t source, dest;
        int source_port, dest_port;
        bool midi, feedback;
    };
    std::vector<CopiedNode> clipboard_nodes_;
    std::vector<CopiedEdge> clipboard_edges_;
    struct Group {
        unsigned id;
        std::string title;
        std::set<host::NodeId> nodes;
    };
    std::vector<Group> groups_;
    unsigned next_group_id_ = 1;
    bool overview_visible_ = false;
    bool editor_ink_enabled_ = false;

    // Last-seen modifier state from on_mouse_event, consumed in on_mouse_up
    // to pick the connect/connect_midi/connect_feedback variant.
    uint16_t last_modifiers_ = 0;

    // Hosted plugin editors, keyed by node. Each EditorAttachment co-owns the
    // node's PluginSlot for its lifetime.
    std::function<WindowHost*(host::NodeId)> editor_host_provider_;
    std::unordered_map<host::NodeId, std::unique_ptr<EditorAttachment>> open_editors_;
};

} // namespace pulp::view::widgets

#else // !__has_include(<pulp/host/signal_graph.hpp>)
#define PULP_VIEW_HAS_GRAPH_EDITOR_VIEW 0
#endif
