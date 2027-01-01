#include <algorithm>
#include <cmath>
#include <limits>
#include <pulp/view/widgets/graph_editor_view.hpp>
#include <pulp/view/pointer_dispatch.hpp>

namespace pulp::view::widgets {

namespace {

// Color palette per edge kind.
constexpr canvas::Color kAudioColor = {0.30f, 0.55f, 0.95f, 1.0f};      // blue
constexpr canvas::Color kMidiColor = {0.30f, 0.85f, 0.45f, 1.0f};       // green
constexpr canvas::Color kAutomationColor = {0.95f, 0.85f, 0.20f, 1.0f}; // yellow
constexpr canvas::Color kFeedbackColor = {0.95f, 0.40f, 0.40f, 1.0f};   // red

constexpr canvas::Color kNodeFill = {0.18f, 0.18f, 0.20f, 1.0f};
constexpr canvas::Color kNodeStroke = {0.40f, 0.40f, 0.45f, 1.0f};
constexpr canvas::Color kNodeStrokeSel = {0.95f, 0.85f, 0.20f, 1.0f};
constexpr canvas::Color kNodeText = {0.92f, 0.92f, 0.92f, 1.0f};

inline canvas::Color edge_color(GraphEditorView::EdgeKind k) {
    switch (k) {
    case GraphEditorView::EdgeKind::Midi:
        return kMidiColor;
    case GraphEditorView::EdgeKind::Automation:
        return kAutomationColor;
    case GraphEditorView::EdgeKind::Feedback:
        return kFeedbackColor;
    case GraphEditorView::EdgeKind::Audio:
    default:
        return kAudioColor;
    }
}

inline GraphEditorView::EdgeKind kind_of(const host::Connection& c) {
    if (c.feedback)
        return GraphEditorView::EdgeKind::Feedback;
    if (c.automation)
        return GraphEditorView::EdgeKind::Automation;
    if (c.midi)
        return GraphEditorView::EdgeKind::Midi;
    return GraphEditorView::EdgeKind::Audio;
}

inline float dist2(float ax, float ay, float bx, float by) {
    const float dx = ax - bx, dy = ay - by;
    return dx * dx + dy * dy;
}

} // namespace

void GraphEditorView::remap_groups_(const std::unordered_map<host::NodeId, std::string>& before,
                                    const std::unordered_map<std::string, host::NodeId>& after) {
    for (auto& group : groups_) {
        std::set<host::NodeId> remapped;
        for (auto id : group.nodes) {
            const auto identity = before.find(id);
            if (identity == before.end())
                continue;
            const auto restored = after.find(identity->second);
            if (restored != after.end())
                remapped.insert(restored->second);
        }
        group.nodes = std::move(remapped);
    }
    std::erase_if(groups_, [](const Group& group) { return group.nodes.size() < 2; });
}

void GraphEditorView::cancel_interaction_() {
    if (panning_)
        canvas_pan_ = pan_before_;
    for (const auto& [id, position] : drag_positions_before_) {
        if (graph_.node(id))
            positions_[id] = position;
    }
    drag_positions_before_.clear();
    drag_checkpoint_.reset();
    panning_ = dragging_ = dragging_nodes_ = false;
    drag_src_port_ = -1;
    request_repaint();
}

void GraphEditorView::set_canvas_zoom(float zoom, Point anchor) {
    if (!std::isfinite(zoom))
        return;
    const Point world = screen_to_canvas(anchor);
    canvas_zoom_ = std::clamp(zoom, 0.25f, 4.0f);
    canvas_pan_ = {anchor.x - world.x * canvas_zoom_, anchor.y - world.y * canvas_zoom_};
    request_repaint();
}

void GraphEditorView::pan_canvas(float dx, float dy) {
    if (std::isfinite(dx) && std::isfinite(dy)) {
        canvas_pan_.x += dx;
        canvas_pan_.y += dy;
        request_repaint();
    }
}

host::GraphEditorLayout GraphEditorView::editor_layout() const {
    host::GraphEditorLayout layout;
    for (const auto& [id, p] : positions_) {
        if (graph_.node(id))
            layout.emplace(id, std::make_pair(p.x, p.y));
    }
    return layout;
}

host::NodeId GraphEditorView::add_gain_node_at(Point p, std::string name) {
    if (panning_ || dragging_ || dragging_nodes_)
        cancel_interaction_();
    if (!std::isfinite(p.x) || !std::isfinite(p.y))
        return 0;
    auto before = host::GraphEditHistory::checkpoint(graph_, editor_layout());
    if (!before.valid())
        return 0;
    auto mutation = graph_.mutation_checkpoint();
    const auto id = graph_.add_gain_node(name);
    if (id == 0)
        return 0;
    set_node_position(id, p.x, p.y);
    const auto recorded = history_.commit(std::move(before), graph_, "add node", editor_layout());
    if (!recorded.ok()) {
        graph_.remove_node(id);
        positions_.erase(id);
        mutation.rollback();
        request_repaint();
        return 0;
    }
    mutation.commit();
    selected_nodes_.clear();
    selected_nodes_.insert(id);
    request_repaint();
    return id;
}

bool GraphEditorView::undo() {
    if (panning_ || dragging_ || dragging_nodes_)
        cancel_interaction_();
    const auto identities = host::GraphSerializer::saved_node_identities(graph_);
    auto result = history_.undo(graph_);
    if (!result.ok())
        return false;
    open_editors_.clear();
    selected_nodes_.clear();
    remap_groups_(identities, result.node_ids);
    panning_ = dragging_ = dragging_nodes_ = false;
    drag_checkpoint_.reset();
    drag_positions_before_.clear();
    positions_.clear();
    for (const auto& [id, point] : result.editor_layout)
        positions_[id] = {point.first, point.second};
    auto_layout();
    request_repaint();
    return true;
}

bool GraphEditorView::redo() {
    if (panning_ || dragging_ || dragging_nodes_)
        cancel_interaction_();
    const auto identities = host::GraphSerializer::saved_node_identities(graph_);
    auto result = history_.redo(graph_);
    if (!result.ok())
        return false;
    open_editors_.clear();
    selected_nodes_.clear();
    remap_groups_(identities, result.node_ids);
    panning_ = dragging_ = dragging_nodes_ = false;
    drag_checkpoint_.reset();
    drag_positions_before_.clear();
    positions_.clear();
    for (const auto& [id, point] : result.editor_layout)
        positions_[id] = {point.first, point.second};
    auto_layout();
    request_repaint();
    return true;
}

bool GraphEditorView::copy_selection() {
    if (selected_nodes_.empty())
        return false;
    std::vector<CopiedNode> nodes;
    std::vector<CopiedEdge> edges;
    std::unordered_map<host::NodeId, std::size_t> indices;
    float min_x = std::numeric_limits<float>::max();
    float min_y = std::numeric_limits<float>::max();
    for (auto id : selected_nodes_) {
        const auto* n = graph_.node(id);
        if (!n)
            return false;
        switch (n->type) {
        case host::NodeType::AudioInput:
        case host::NodeType::AudioOutput:
        case host::NodeType::Gain:
        case host::NodeType::MidiInput:
        case host::NodeType::MidiOutput:
            break;
        default:
            return false;
        }
        auto p = node_origin_(id);
        min_x = std::min(min_x, p.x);
        min_y = std::min(min_y, p.y);
        indices[id] = nodes.size();
        nodes.push_back(
            {n->type,
             n->name,
             {p.x, p.y},
             n->type == host::NodeType::AudioInput ? n->num_output_ports : n->num_input_ports,
             n->gain});
    }
    for (const auto& c : graph_.connections()) {
        auto src = indices.find(c.source_node), dst = indices.find(c.dest_node);
        if (src == indices.end() || dst == indices.end())
            continue;
        if (c.automation || c.audio_rate_modulation || c.sidechain)
            return false;
        edges.push_back({src->second, dst->second, static_cast<int>(c.source_port),
                         static_cast<int>(c.dest_port), c.midi, c.feedback});
    }
    for (auto& n : nodes) {
        n.position.x -= min_x;
        n.position.y -= min_y;
    }
    clipboard_nodes_ = std::move(nodes);
    clipboard_edges_ = std::move(edges);
    return true;
}

bool GraphEditorView::paste_at(Point origin) {
    if (panning_ || dragging_ || dragging_nodes_)
        cancel_interaction_();
    if (clipboard_nodes_.empty() || !std::isfinite(origin.x) || !std::isfinite(origin.y))
        return false;
    auto before = host::GraphEditHistory::checkpoint(graph_, editor_layout());
    if (!before.valid())
        return false;
    auto mutation = graph_.mutation_checkpoint();
    std::vector<host::NodeId> created;
    const auto rollback = [&] {
        for (auto id : created) {
            graph_.remove_node(id);
            positions_.erase(id);
        }
        mutation.rollback();
        request_repaint();
    };
    for (const auto& copy : clipboard_nodes_) {
        host::NodeId id = 0;
        switch (copy.type) {
        case host::NodeType::AudioInput:
            id = graph_.add_input_node(copy.channels, copy.name);
            break;
        case host::NodeType::AudioOutput:
            id = graph_.add_output_node(copy.channels, copy.name);
            break;
        case host::NodeType::Gain:
            id = graph_.add_gain_node(copy.name);
            break;
        case host::NodeType::MidiInput:
            id = graph_.add_midi_input_node(copy.name);
            break;
        case host::NodeType::MidiOutput:
            id = graph_.add_midi_output_node(copy.name);
            break;
        default:
            rollback();
            return false;
        }
        if (id == 0) {
            rollback();
            return false;
        }
        created.push_back(id);
        set_node_position(id, origin.x + copy.position.x, origin.y + copy.position.y);
        if (copy.type == host::NodeType::Gain && !graph_.set_node_gain(id, copy.gain)) {
            rollback();
            return false;
        }
    }
    for (const auto& edge : clipboard_edges_) {
        bool ok = false;
        if (edge.midi)
            ok = graph_.connect_midi(created[edge.source], created[edge.dest]);
        else if (edge.feedback)
            ok = graph_.connect_feedback(created[edge.source], edge.source_port, created[edge.dest],
                                         edge.dest_port);
        else
            ok = graph_.connect(created[edge.source], edge.source_port, created[edge.dest],
                                edge.dest_port);
        if (!ok) {
            rollback();
            return false;
        }
    }
    const auto recorded =
        history_.commit(std::move(before), graph_, "paste nodes", editor_layout());
    if (!recorded.ok()) {
        rollback();
        return false;
    }
    mutation.commit();
    selected_nodes_.clear();
    selected_nodes_.insert(created.begin(), created.end());
    request_repaint();
    return true;
}

unsigned GraphEditorView::create_group(std::string title) {
    if (selected_nodes_.size() < 2)
        return 0;
    const auto id = next_group_id_++;
    groups_.push_back({id, std::move(title), selected_nodes_});
    request_repaint();
    return id;
}

bool GraphEditorView::ungroup(unsigned id) {
    auto it = std::find_if(groups_.begin(), groups_.end(),
                           [id](const Group& group) { return group.id == id; });
    if (it == groups_.end())
        return false;
    groups_.erase(it);
    request_repaint();
    return true;
}

void GraphEditorView::auto_layout() {
    // Simple grid: 4 columns, top-left origin at (40, 40).
    const auto& nodes = graph_.nodes();
    int i = 0;
    for (const auto& n : nodes) {
        if (positions_.find(n.id) != positions_.end()) {
            ++i;
            continue;
        }
        const int col = i % 4;
        const int row = i / 4;
        positions_[n.id] = {40.0f + col * (kNodeWidth + 60.0f),
                            40.0f + row * (kNodeHeight + 60.0f)};
        ++i;
    }
}

GraphEditorView::Pos GraphEditorView::node_origin_(host::NodeId id) const {
    auto it = positions_.find(id);
    return it != positions_.end() ? it->second : Pos{0, 0};
}

GraphEditorView::Pos GraphEditorView::input_port_pos_(host::NodeId id, int port) const {
    auto p = node_origin_(id);
    return {p.x, p.y + 24.0f + port * kPortSpacing};
}

GraphEditorView::Pos GraphEditorView::output_port_pos_(host::NodeId id, int port) const {
    auto p = node_origin_(id);
    return {p.x + kNodeWidth, p.y + 24.0f + port * kPortSpacing};
}

bool GraphEditorView::hit_node_(float mx, float my, host::NodeId& out_id) const {
    for (const auto& n : graph_.nodes()) {
        auto p = node_origin_(n.id);
        if (mx >= p.x && mx <= p.x + kNodeWidth && my >= p.y && my <= p.y + kNodeHeight) {
            out_id = n.id;
            return true;
        }
    }
    return false;
}

bool GraphEditorView::hit_input_port_(float mx, float my, host::NodeId& out_id,
                                      int& out_port) const {
    const float r2 = (kPortRadius + 2.0f) * (kPortRadius + 2.0f);
    for (const auto& n : graph_.nodes()) {
        for (int p = 0; p < n.num_input_ports; ++p) {
            auto pp = input_port_pos_(n.id, p);
            if (dist2(mx, my, pp.x, pp.y) <= r2) {
                out_id = n.id;
                out_port = p;
                return true;
            }
        }
    }
    return false;
}

bool GraphEditorView::hit_output_port_(float mx, float my, host::NodeId& out_id,
                                       int& out_port) const {
    const float r2 = (kPortRadius + 2.0f) * (kPortRadius + 2.0f);
    for (const auto& n : graph_.nodes()) {
        for (int p = 0; p < n.num_output_ports; ++p) {
            auto pp = output_port_pos_(n.id, p);
            if (dist2(mx, my, pp.x, pp.y) <= r2) {
                out_id = n.id;
                out_port = p;
                return true;
            }
        }
    }
    return false;
}

void GraphEditorView::paint_node_(canvas::Canvas& c, const host::GraphNode& n) {
    auto p = node_origin_(n.id);
    c.set_fill_color(kNodeFill);
    c.fill_rect(p.x, p.y, kNodeWidth, kNodeHeight);
    c.set_stroke_color(is_selected(n.id) ? kNodeStrokeSel : kNodeStroke);
    if (editor_ink_enabled_ && is_selected(n.id))
        c.stroke_rect(p.x, p.y, kNodeWidth, kNodeHeight);
    else
        c.stroke_path(nullptr, 0);
    // Title
    c.set_fill_color(kNodeText);
    c.fill_text(n.name.empty() ? "(unnamed)" : n.name, p.x + 8, p.y + 14);
    // Ports
    for (int i = 0; i < n.num_input_ports; ++i) {
        auto pp = input_port_pos_(n.id, i);
        c.set_fill_color(kAudioColor);
        c.fill_circle(pp.x, pp.y, kPortRadius);
    }
    for (int i = 0; i < n.num_output_ports; ++i) {
        auto pp = output_port_pos_(n.id, i);
        c.set_fill_color(kAudioColor);
        c.fill_circle(pp.x, pp.y, kPortRadius);
    }
}

void GraphEditorView::paint_connection_(canvas::Canvas& c, const host::Connection& conn) {
    auto kind = kind_of(conn);
    Pos from, to;
    if (conn.automation) {
        from = output_port_pos_(conn.source_node, (int)conn.source_port);
        to = node_origin_(conn.dest_node);
        to.y += 14.0f; // connect to title bar area for automation
    } else {
        from = output_port_pos_(conn.source_node, (int)conn.source_port);
        to = input_port_pos_(conn.dest_node, (int)conn.dest_port);
    }
    const float dx = std::max(40.0f, std::abs(to.x - from.x) * 0.5f);
    c.set_stroke_color(edge_color(kind));
    c.begin_path();
    c.move_to(from.x, from.y);
    c.cubic_to(from.x + dx, from.y, to.x - dx, to.y, to.x, to.y);
    if (editor_ink_enabled_)
        c.stroke_current_path();
    else
        c.stroke_path(nullptr, 0);
}

void GraphEditorView::paint_ghost_(canvas::Canvas& c) {
    if (!dragging_)
        return;
    Pos origin = drag_src_is_output_ ? output_port_pos_(drag_src_node_, drag_src_port_)
                                     : input_port_pos_(drag_src_node_, drag_src_port_);
    const float dx = std::max(40.0f, std::abs(drag_cursor_.x - origin.x) * 0.5f);
    c.set_stroke_color({0.7f, 0.7f, 0.7f, 0.6f});
    c.begin_path();
    c.move_to(origin.x, origin.y);
    c.cubic_to(origin.x + dx, origin.y, drag_cursor_.x - dx, drag_cursor_.y, drag_cursor_.x,
               drag_cursor_.y);
    if (editor_ink_enabled_)
        c.stroke_current_path();
    else
        c.stroke_path(nullptr, 0);
}

void GraphEditorView::paint_groups_(canvas::Canvas& c) {
    for (const auto& group : groups_) {
        float left = std::numeric_limits<float>::max();
        float top = std::numeric_limits<float>::max();
        float right = std::numeric_limits<float>::lowest();
        float bottom = std::numeric_limits<float>::lowest();
        for (auto id : group.nodes) {
            if (!graph_.node(id))
                continue;
            auto p = node_origin_(id);
            left = std::min(left, p.x);
            top = std::min(top, p.y);
            right = std::max(right, p.x + kNodeWidth);
            bottom = std::max(bottom, p.y + kNodeHeight);
        }
        if (left > right)
            continue;
        c.set_fill_color({0.24f, 0.35f, 0.55f, 0.18f});
        c.fill_rect(left - 16, top - 32, right - left + 32, bottom - top + 48);
        c.set_fill_color(kNodeText);
        c.fill_text(group.title, left - 8, top - 16);
    }
}

Rect GraphEditorView::graph_bounds_() const {
    float left = std::numeric_limits<float>::max();
    float top = std::numeric_limits<float>::max();
    float right = std::numeric_limits<float>::lowest();
    float bottom = std::numeric_limits<float>::lowest();
    for (const auto& node : graph_.nodes()) {
        auto p = node_origin_(node.id);
        left = std::min(left, p.x);
        top = std::min(top, p.y);
        right = std::max(right, p.x + kNodeWidth);
        bottom = std::max(bottom, p.y + kNodeHeight);
    }
    if (left > right)
        return {0, 0, 1, 1};
    return {left, top, std::max(1.0f, right - left), std::max(1.0f, bottom - top)};
}

Rect GraphEditorView::overview_rect_() const {
    auto b = local_bounds();
    return {b.x + std::max(0.0f, b.width - 170.0f), b.y + std::max(0.0f, b.height - 110.0f),
            std::min(160.0f, b.width), std::min(100.0f, b.height)};
}

void GraphEditorView::paint_overview_(canvas::Canvas& c) {
    if (!overview_visible_ || graph_.nodes().empty())
        return;
    const auto map = overview_rect_();
    const auto world = graph_bounds_();
    const float scale = std::min((map.width - 16) / world.width, (map.height - 16) / world.height);
    if (scale <= 0)
        return;
    const float ox = map.x + 8 - world.x * scale;
    const float oy = map.y + 8 - world.y * scale;
    c.set_fill_color({0.08f, 0.10f, 0.15f, 0.94f});
    c.fill_rect(map.x, map.y, map.width, map.height);
    c.set_fill_color({0.38f, 0.56f, 0.82f, 1.0f});
    for (const auto& n : graph_.nodes()) {
        const auto p = node_origin_(n.id);
        c.fill_rect(ox + p.x * scale, oy + p.y * scale, kNodeWidth * scale, kNodeHeight * scale);
    }
    const auto view = local_bounds();
    const auto top_left = screen_to_canvas({view.x, view.y});
    const auto bottom_right = screen_to_canvas({view.right(), view.bottom()});
    const float left = std::max(map.x + 1.0f, ox + top_left.x * scale);
    const float top = std::max(map.y + 1.0f, oy + top_left.y * scale);
    const float right = std::min(map.right() - 1.0f, ox + bottom_right.x * scale);
    const float bottom = std::min(map.bottom() - 1.0f, oy + bottom_right.y * scale);
    if (right > left && bottom > top) {
        c.set_stroke_color({0.95f, 0.85f, 0.20f, 1.0f});
        c.stroke_rect(left, top, right - left, bottom - top);
    }
}

void GraphEditorView::paint(canvas::Canvas& c) {
    const bool transformed = canvas_pan_.x != 0.0f || canvas_pan_.y != 0.0f || canvas_zoom_ != 1.0f;
    if (transformed) {
        c.save();
        c.translate(canvas_pan_.x, canvas_pan_.y);
        c.scale(canvas_zoom_, canvas_zoom_);
    }
    paint_groups_(c);
    // Connections first so nodes paint over them.
    for (const auto& conn : graph_.connections()) {
        paint_connection_(c, conn);
    }
    paint_ghost_(c);
    for (const auto& n : graph_.nodes()) {
        paint_node_(c, n);
    }
    if (transformed)
        c.restore();
    paint_overview_(c);
}

void GraphEditorView::on_mouse_event(const MouseEvent& ev) {
    // Capture modifier state for on_mouse_up; the legacy callbacks only
    // give us a Point. The base class dispatches through this overload
    // before the per-phase callbacks.
    last_modifiers_ = ev.modifiers;
    last_button_ = ev.button;
    if (ev.is_cancelled) {
        cancel_interaction_();
        return;
    }
    if (ev.button == MouseButton::middle) {
        if (ev.isPress()) {
            panning_ = true;
            pan_before_ = canvas_pan_;
            drag_cursor_ = {ev.position.x, ev.position.y};
        } else if (ev.isDrag() && panning_) {
            pan_canvas(ev.position.x - drag_cursor_.x, ev.position.y - drag_cursor_.y);
            drag_cursor_ = {ev.position.x, ev.position.y};
        } else if (ev.isRelease()) {
            panning_ = false;
        }
        return;
    }
    if (ev.is_wheel) {
        View* root = this;
        while (root->parent())
            root = root->parent();
        const Point anchor = point_to_local(ev.position, this, root);
        if (ev.isMainModifier()) {
            set_canvas_zoom(canvas_zoom_ * std::exp(-ev.scroll_delta_y * 0.01f), anchor);
        } else {
            pan_canvas(-ev.scroll_delta_x, -ev.scroll_delta_y);
        }
        return;
    }
    // A double-click on a node opens its plugin editor. open_node_editor is
    // idempotent, so a press+release pair that both carry click_count == 2
    // opens it exactly once. `automatic` covers the headless convention.
    if (ev.click_count >= 2 &&
        (ev.phase == MousePhase::press || ev.phase == MousePhase::automatic)) {
        host::NodeId nid = 0;
        const auto world = screen_to_canvas(ev.position);
        if ((!overview_visible_ || !overview_rect_().contains(ev.position)) &&
            hit_node_(world.x, world.y, nid)) {
            open_node_editor(nid);
        }
    }
    View::on_mouse_event(ev);
}

void GraphEditorView::on_gesture_event(const GestureEvent& ev) {
    if (ev.phase == GesturePhase::began || ev.phase == GesturePhase::ended ||
        ev.phase == GesturePhase::cancelled) {
        gesture_cumulative_scale_ = 1.0f;
        return;
    }
    if (!std::isfinite(ev.delta_scale) || !std::isfinite(ev.scale) || ev.scale <= 0.0f)
        return;
    const bool incremental =
        ev.scale == 1.0f || std::abs(ev.scale - (1.0f + ev.delta_scale)) < 0.0001f;
    const float factor = incremental ? 1.0f + ev.delta_scale : ev.scale / gesture_cumulative_scale_;
    gesture_cumulative_scale_ = ev.scale;
    View* root = this;
    while (root->parent())
        root = root->parent();
    const Point anchor = point_to_local(ev.position, this, root);
    set_canvas_zoom(canvas_zoom_ * factor, anchor);
}

bool GraphEditorView::on_key_event(const KeyEvent& ev) {
    if (!ev.is_down)
        return false;
    if (panning_ || dragging_ || dragging_nodes_)
        cancel_interaction_();
    if (ev.isMainModifier() && ev.key == KeyCode::c)
        return copy_selection();
    if (ev.isMainModifier() && ev.key == KeyCode::v) {
        auto b = local_bounds();
        return paste_at(screen_to_canvas({b.x + b.width / 2, b.y + b.height / 2}));
    }
    if (ev.isMainModifier() && ev.key == KeyCode::z)
        return ev.isShiftDown() ? redo() : undo();
    if (selected_nodes_.empty())
        return false;
    if (ev.key == KeyCode::backspace || ev.key == KeyCode::delete_) {
        if (graph_.is_prepared())
            return false;
        for (const auto& node : graph_.nodes()) {
            switch (node.type) {
            case host::NodeType::AudioInput:
            case host::NodeType::AudioOutput:
            case host::NodeType::Gain:
            case host::NodeType::MidiInput:
            case host::NodeType::MidiOutput:
                break;
            default:
                return false;
            }
        }
        const auto regions = graph_.sample_regions();
        for (auto id : selected_nodes_) {
            if (!graph_.node(id))
                return false;
            for (const auto& region : regions) {
                if (std::find(region.input_boundaries.begin(), region.input_boundaries.end(), id) !=
                        region.input_boundaries.end() ||
                    std::find(region.output_boundaries.begin(), region.output_boundaries.end(),
                              id) != region.output_boundaries.end() ||
                    std::any_of(region.members.begin(), region.members.end(),
                                [id](const auto& member) { return member.node == id; }))
                    return false;
            }
        }
        auto before = host::GraphEditHistory::checkpoint(graph_, editor_layout());
        if (!before.valid() || history_.retained_bytes() > history_.byte_budget())
            return false;
        if (2 * before.document.size() + 16 > history_.byte_budget() - history_.retained_bytes())
            return false;
        host::SignalGraph restore_trial;
        restore_trial.set_limits(graph_.limits());
        const auto trial =
            host::GraphSerializer::from_saved_document(restore_trial, before.document);
        if (!trial.ok || !trial.unrestored_node_ids.empty())
            return false;
        const auto trial_diff = host::diff_graph_documents(
            before.document,
            host::GraphSerializer::to_saved_document(restore_trial, trial.editor_layout));
        if (!trial_diff.ok() || !trial_diff.equal() || !trial_diff.layout_changed.empty())
            return false;
        const auto old_identities = host::GraphSerializer::saved_node_identities(graph_);
        const auto old_selection = selected_nodes_;
        const auto rollback = [&] {
            const auto restored =
                host::GraphSerializer::from_saved_document(graph_, before.document);
            if (restored.ok) {
                positions_.clear();
                for (const auto& [id, point] : restored.editor_layout)
                    positions_[id] = {point.first, point.second};
                remap_groups_(old_identities, restored.identity_node_ids);
                selected_nodes_.clear();
                for (auto id : old_selection) {
                    const auto identity = old_identities.find(id);
                    if (identity == old_identities.end())
                        continue;
                    const auto replacement = restored.identity_node_ids.find(identity->second);
                    if (replacement != restored.identity_node_ids.end())
                        selected_nodes_.insert(replacement->second);
                }
            }
            request_repaint();
        };
        std::size_t removed = 0;
        for (auto id : selected_nodes_) {
            if (!graph_.remove_node(id)) {
                if (removed != 0)
                    rollback();
                return false;
            }
            ++removed;
        }
        auto commit_before = before;
        if (!history_.commit(std::move(commit_before), graph_, "delete nodes", editor_layout())
                 .ok()) {
            rollback();
            return false;
        }
        for (auto id : old_selection) {
            close_node_editor(id);
            positions_.erase(id);
            for (auto& group : groups_)
                group.nodes.erase(id);
        }
        std::erase_if(groups_, [](const Group& group) { return group.nodes.size() < 2; });
        selected_nodes_.clear();
        request_repaint();
        return true;
    }
    float dx = 0, dy = 0;
    const float step = ev.isShiftDown() ? 10.0f : 1.0f;
    switch (ev.key) {
    case KeyCode::left:
        dx = -step;
        break;
    case KeyCode::right:
        dx = step;
        break;
    case KeyCode::up:
        dy = -step;
        break;
    case KeyCode::down:
        dy = step;
        break;
    default:
        return false;
    }
    auto before = host::GraphEditHistory::checkpoint(graph_, editor_layout());
    if (!before.valid())
        return false;
    std::unordered_map<host::NodeId, Pos> old_positions;
    for (auto id : selected_nodes_) {
        if (!graph_.node(id))
            return false;
        old_positions[id] = node_origin_(id);
    }
    for (auto id : selected_nodes_) {
        auto& p = positions_[id];
        p.x += dx;
        p.y += dy;
    }
    if (!history_.commit(std::move(before), graph_, "move nodes", editor_layout()).ok()) {
        for (const auto& [id, position] : old_positions)
            positions_[id] = position;
        request_repaint();
        return false;
    }
    request_repaint();
    return true;
}

bool GraphEditorView::open_node_editor(host::NodeId id) {
    if (is_editor_open(id))
        return true;
    if (!editor_host_provider_)
        return false;
    const host::GraphNode* n = graph_.node(id);
    if (!n || !n->plugin)
        return false;
    WindowHost* host = editor_host_provider_(id);
    if (!host)
        return false;
    // EditorAttachment co-owns the node's PluginSlot (copies the shared_ptr),
    // so the editor stays valid even if the node is later removed.
    auto attachment = EditorAttachment::create(n->plugin, host);
    if (!attachment)
        return false;
    open_editors_[id] = std::move(attachment);
    return true;
}

void GraphEditorView::close_node_editor(host::NodeId id) {
    // Erasing the attachment runs ~EditorAttachment: detach the child view and
    // destroy the hosted editor, in order.
    open_editors_.erase(id);
}

void GraphEditorView::on_mouse_down(Point pos) {
    if (panning_ || dragging_ || dragging_nodes_)
        cancel_interaction_();
    drag_checkpoint_.reset();
    drag_positions_before_.clear();
    if (overview_visible_ && !graph_.nodes().empty() && overview_rect_().contains(pos)) {
        const auto map = overview_rect_();
        const auto world = graph_bounds_();
        const float scale =
            std::min((map.width - 16) / world.width, (map.height - 16) / world.height);
        if (scale > 0) {
            const Point target{world.x + (pos.x - map.x - 8) / scale,
                               world.y + (pos.y - map.y - 8) / scale};
            const auto view = local_bounds();
            canvas_pan_ = {view.x + view.width / 2 - target.x * canvas_zoom_,
                           view.y + view.height / 2 - target.y * canvas_zoom_};
            request_repaint();
        }
        return;
    }
    if (last_button_ == MouseButton::middle) {
        panning_ = true;
        pan_before_ = canvas_pan_;
        drag_cursor_ = {pos.x, pos.y};
        return;
    }
    const Point world = screen_to_canvas(pos);
    const float mx = world.x, my = world.y;
    host::NodeId nid = 0;
    int port = -1;
    if (hit_output_port_(mx, my, nid, port)) {
        dragging_ = true;
        drag_src_node_ = nid;
        drag_src_port_ = port;
        drag_src_is_output_ = true;
        drag_cursor_ = {mx, my};
    } else if (hit_input_port_(mx, my, nid, port)) {
        dragging_ = true;
        drag_src_node_ = nid;
        drag_src_port_ = port;
        drag_src_is_output_ = false;
        drag_cursor_ = {mx, my};
    } else if (hit_node_(mx, my, nid)) {
        if ((last_modifiers_ & kModShift) != 0) {
            if (!selected_nodes_.erase(nid))
                selected_nodes_.insert(nid);
        } else if (!selected_nodes_.contains(nid)) {
            selected_nodes_.clear();
            selected_nodes_.insert(nid);
        }
        dragging_nodes_ = selected_nodes_.contains(nid);
        drag_last_world_ = world;
        if (dragging_nodes_)
            drag_checkpoint_ = host::GraphEditHistory::checkpoint(graph_, editor_layout());
        if (dragging_nodes_ && (!drag_checkpoint_ || !drag_checkpoint_->valid()))
            dragging_nodes_ = false;
        if (dragging_nodes_) {
            for (auto id : selected_nodes_)
                drag_positions_before_[id] = node_origin_(id);
        }
    } else {
        if ((last_modifiers_ & kModShift) == 0)
            selected_nodes_.clear();
    }
    request_repaint();
}

void GraphEditorView::on_mouse_drag(Point pos) {
    if (panning_) {
        pan_canvas(pos.x - drag_cursor_.x, pos.y - drag_cursor_.y);
        drag_cursor_ = {pos.x, pos.y};
    } else if (dragging_nodes_) {
        const Point world = screen_to_canvas(pos);
        for (auto id : selected_nodes_) {
            auto& p = positions_[id];
            p.x += world.x - drag_last_world_.x;
            p.y += world.y - drag_last_world_.y;
        }
        drag_last_world_ = world;
        request_repaint();
    } else if (dragging_) {
        const Point world = screen_to_canvas(pos);
        drag_cursor_ = {world.x, world.y};
        request_repaint();
    }
}

void GraphEditorView::on_mouse_up(Point pos) {
    if (panning_) {
        panning_ = false;
        return;
    }
    if (dragging_nodes_) {
        dragging_nodes_ = false;
        if (drag_checkpoint_ && drag_checkpoint_->valid() &&
            !history_.commit(std::move(*drag_checkpoint_), graph_, "move nodes", editor_layout())
                 .ok()) {
            for (const auto& [id, position] : drag_positions_before_)
                positions_[id] = position;
            request_repaint();
        }
        drag_checkpoint_.reset();
        drag_positions_before_.clear();
        return;
    }
    if (!dragging_)
        return;
    const Point world = screen_to_canvas(pos);
    const float mx = world.x, my = world.y;
    const bool shift = (last_modifiers_ & kModShift) != 0;
    const bool alt = (last_modifiers_ & kModAlt) != 0;

    host::NodeId other_id = 0;
    int other_port = -1;
    auto before = host::GraphEditHistory::checkpoint(graph_, editor_layout());
    if (!before.valid()) {
        cancel_interaction_();
        return;
    }
    const auto event_before = graph_.graph_event_edge();
    if (event_before) {
        host::SignalGraph restore_trial;
        restore_trial.set_limits(graph_.limits());
        if (!host::GraphSerializer::copy_custom_node_types(graph_, restore_trial)) {
            cancel_interaction_();
            return;
        }
        host::GraphLoadOptions options;
        options.include_default_plugin_roots = false;
        const auto trial =
            host::GraphSerializer::from_saved_document(restore_trial, before.document, options);
        if (!trial.ok || !trial.missing_plugins.empty() ||
            !trial.missing_custom_node_types.empty() || !trial.state_restore_failures.empty() ||
            !trial.unrestored_node_ids.empty()) {
            cancel_interaction_();
            return;
        }
    }
    const auto rollback_document = event_before ? before.document : std::string{};
    const auto connections_before = graph_.connections();
    if (drag_src_is_output_) {
        if (hit_input_port_(mx, my, other_id, other_port)) {
            if (shift) {
                graph_.connect_feedback(drag_src_node_, drag_src_port_, other_id, other_port);
            } else if (alt) {
                graph_.connect_midi(drag_src_node_, other_id);
            } else {
                graph_.connect(drag_src_node_, drag_src_port_, other_id, other_port);
            }
        }
    } else {
        if (hit_output_port_(mx, my, other_id, other_port)) {
            if (shift) {
                graph_.connect_feedback(other_id, other_port, drag_src_node_, drag_src_port_);
            } else if (alt) {
                graph_.connect_midi(other_id, drag_src_node_);
            } else {
                graph_.connect(other_id, other_port, drag_src_node_, drag_src_port_);
            }
        }
    }
    dragging_ = false;
    drag_src_port_ = -1;
    if (graph_.connections().size() == connections_before.size() + 1) {
        const auto added = graph_.connections().back();
        if (!history_.commit(std::move(before), graph_, "connect nodes", editor_layout()).ok()) {
            std::vector<host::Connection> prior;
            for (const auto& edge : connections_before) {
                if (edge == added)
                    prior.push_back(edge);
            }
            for (std::size_t i = 0; i <= prior.size(); ++i)
                graph_.disconnect(added.source_node, added.source_port, added.dest_node,
                                  added.dest_port);
            for (const auto& edge : prior) {
                if (edge.midi)
                    graph_.connect_midi(edge.source_node, edge.dest_node);
                else if (edge.feedback)
                    graph_.connect_feedback(edge.source_node, edge.source_port, edge.dest_node,
                                            edge.dest_port);
                else
                    graph_.connect(edge.source_node, edge.source_port, edge.dest_node,
                                   edge.dest_port);
            }
            if (event_before && !graph_.graph_event_edge() &&
                graph_.connect_graph_event(*event_before) !=
                    host::GraphEventBindingResult::Accepted) {
                const auto identities = host::GraphSerializer::saved_node_identities(graph_);
                const auto selected_before = selected_nodes_;
                const auto restored =
                    host::GraphSerializer::from_saved_document(graph_, rollback_document);
                if (restored.ok) {
                    positions_.clear();
                    for (const auto& [id, point] : restored.editor_layout)
                        positions_[id] = {point.first, point.second};
                    remap_groups_(identities, restored.identity_node_ids);
                    selected_nodes_.clear();
                    for (auto id : selected_before) {
                        const auto identity = identities.find(id);
                        if (identity == identities.end())
                            continue;
                        const auto replacement = restored.identity_node_ids.find(identity->second);
                        if (replacement != restored.identity_node_ids.end())
                            selected_nodes_.insert(replacement->second);
                    }
                    open_editors_.clear();
                }
            }
        }
    }
    request_repaint();
}

void GraphEditorView::on_mouse_cancel(Point) {
    cancel_interaction_();
}

} // namespace pulp::view::widgets
