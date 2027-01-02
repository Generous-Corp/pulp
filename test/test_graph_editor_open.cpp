// GraphEditorView opening a node's plugin editor — the first real consumer of
// EditorAttachment. Headless: a FakeSlot injected into a SignalGraph node and a
// FakeWindowHost supplied via the editor host provider. The reverse-order case
// is where EditorAttachment's shared-ownership fix (the slot outliving the graph
// node that opened it) is validated through a real widget.

#include <catch2/catch_test_macros.hpp>

#include <pulp/host/custom_node_type.hpp>
#include <pulp/host/plugin_slot.hpp>
#include <pulp/host/signal_graph.hpp>
#include <pulp/view/hosted_editor_attachment.hpp>
#include <pulp/view/pointer_dispatch.hpp>
#include <pulp/view/widgets/graph_editor_view.hpp>
#include <pulp/view/window_host.hpp>

#include <functional>
#include <memory>
#include <vector>

using pulp::host::NodeId;
using pulp::host::SignalGraph;
using pulp::view::widgets::GraphEditorView;

namespace {

// Minimal slot fake that hands out a HostedEditor with a non-null handle.
class FakeSlot : public pulp::host::PluginSlot {
public:
    bool created = false;
    bool destroyed = false;
    int fake_view = 0;

    const pulp::host::PluginInfo& info() const override { return info_; }
    bool is_loaded() const override { return true; }
    bool prepare(double, int) override { return true; }
    void release() override {}
    void process(pulp::audio::BufferView<float>&,
                 const pulp::audio::BufferView<const float>&,
                 const pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&,
                 const pulp::host::ParameterEventQueue&,
                 int) override {}
    std::vector<pulp::host::HostParamInfo> parameters() const override { return {}; }
    float get_parameter(uint32_t) const override { return 0.0f; }
    void set_parameter(uint32_t, float) override {}
    void set_bypass(bool b) override { bypassed_ = b; }
    bool is_bypassed() const override { return bypassed_; }
    std::vector<uint8_t> save_state() const override { return {}; }
    bool restore_state(const std::vector<uint8_t>&) override { return true; }
    bool has_editor() const override { return true; }

#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
    void* create_editor_view() override { return &fake_view; }
    void destroy_editor_view() override {}
#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC diagnostic pop
#endif

    std::unique_ptr<HostedEditor> create_hosted_editor(void* /*parent*/) override {
        auto ed = std::make_unique<HostedEditor>();
        ed->native_handle = &fake_view;
        ed->width = 800;
        ed->height = 600;
        ed->resizable = true;
        created = true;
        return ed;
    }
    void destroy_hosted_editor(std::unique_ptr<HostedEditor> ed) override {
        if (ed) destroyed = true;
    }

    int latency_samples() const override { return 0; }
    int tail_samples() const override { return 0; }

private:
    pulp::host::PluginInfo info_;
    bool bypassed_ = false;
};

// Records the attach/detach traffic EditorAttachment drives.
class FakeWindowHost : public pulp::view::WindowHost {
public:
    void show() override {}
    void hide() override {}
    bool is_visible() const override { return true; }
    void repaint() override {}
    void set_close_callback(std::function<void()>) override {}
    void run_event_loop() override {}

    bool attach_native_child_view(void* v, float, float, float, float) override {
        attached_handle = v;
        attach_calls++;
        return attach_should_succeed;
    }
    bool set_native_child_view_bounds(void*, float, float, float, float) override {
        return true;
    }
    void detach_native_child_view(void* v) override {
        detached_handle = v;
        detach_calls++;
    }
    void* native_window_handle() const override {
        return reinterpret_cast<void*>(0xCAFEBABE);
    }

    int attach_calls = 0;
    int detach_calls = 0;
    bool attach_should_succeed = true;
    void* attached_handle = nullptr;
    void* detached_handle = nullptr;
};

NodeId add_fake_plugin_node(SignalGraph& graph, FakeSlot** out_raw = nullptr) {
    auto slot = std::make_unique<FakeSlot>();
    if (out_raw) *out_raw = slot.get();
    return graph.add_plugin_node(std::move(slot), 2, 2, "Fake");
}

}  // namespace

TEST_CASE("GraphEditorView opens a node's editor through the host provider",
          "[view][graph-editor][editor][issue-11]") {
    SignalGraph graph;
    FakeSlot* raw = nullptr;
    const NodeId id = add_fake_plugin_node(graph, &raw);

    FakeWindowHost host;
    GraphEditorView gev(graph);
    gev.set_editor_host_provider([&](NodeId) { return &host; });

    REQUIRE(gev.open_node_editor(id));
    REQUIRE(gev.is_editor_open(id));
    REQUIRE(raw->created);
    REQUIRE(host.attach_calls == 1);

    // Idempotent: a second open does not re-attach.
    REQUIRE(gev.open_node_editor(id));
    REQUIRE(host.attach_calls == 1);

    gev.set_bounds({0, 0, 800, 400});
    gev.on_mouse_down({60.0f, 80.0f});
    gev.on_mouse_up({60.0f, 80.0f});
    REQUIRE_FALSE(gev.on_key_event({.key = pulp::view::KeyCode::delete_}));
    REQUIRE(graph.node(id) != nullptr);
    REQUIRE(gev.is_editor_open(id));
    REQUIRE(host.detach_calls == 0);

    gev.close_node_editor(id);
    REQUIRE_FALSE(gev.is_editor_open(id));
    REQUIRE(host.detach_calls == 1);
}

TEST_CASE("GraphEditorView double click uses transformed node coordinates outside the overview",
          "[view][graph-editor][editor]") {
    SignalGraph graph;
    const NodeId id = add_fake_plugin_node(graph);
    FakeWindowHost host;
    GraphEditorView editor(graph);
    editor.set_bounds({0, 0, 800, 400});
    editor.set_node_position(id, 100.0f, 80.0f);
    editor.set_editor_host_provider([&](NodeId requested) {
        REQUIRE(requested == id);
        return &host;
    });
    editor.set_canvas_zoom(2.0f, {0.0f, 0.0f});
    editor.pan_canvas(50.0f, 30.0f);

    const auto double_click = [&](pulp::view::Point point) {
        REQUIRE(pulp::view::deliver_mouse_down(editor, &editor, point, 0, 2));
        pulp::view::deliver_mouse_up(editor, &editor, point, 0, 2, {});
    };
    double_click({120.0f, 100.0f}); // the untransformed node location
    REQUIRE(host.attach_calls == 0);
    REQUIRE_FALSE(editor.is_editor_open(id));

    double_click({280.0f, 220.0f}); // inside the transformed node
    REQUIRE(host.attach_calls == 1);
    REQUIRE(editor.is_editor_open(id));
    editor.close_node_editor(id);
    REQUIRE(host.detach_calls == 1);

    editor.pan_canvas(400.0f, 100.0f);
    editor.set_overview_visible(true);
    double_click({680.0f, 330.0f}); // node geometry beneath the overview
    REQUIRE(host.attach_calls == 1);
    REQUIRE_FALSE(editor.is_editor_open(id));
}

TEST_CASE("GraphEditorView open_node_editor is a no-op without a usable host",
          "[view][graph-editor][editor][issue-11]") {
    SignalGraph graph;
    const NodeId id = add_fake_plugin_node(graph);
    GraphEditorView gev(graph);

    SECTION("no provider set") {
        REQUIRE_FALSE(gev.open_node_editor(id));
    }
    SECTION("provider returns no host") {
        gev.set_editor_host_provider([](NodeId) -> pulp::view::WindowHost* { return nullptr; });
        REQUIRE_FALSE(gev.open_node_editor(id));
    }
    REQUIRE_FALSE(gev.is_editor_open(id));
}

TEST_CASE("GraphEditorView open_node_editor rejects an unknown node",
          "[view][graph-editor][editor][issue-11]") {
    SignalGraph graph;
    FakeWindowHost host;
    GraphEditorView gev(graph);
    gev.set_editor_host_provider([&](NodeId) { return &host; });

    REQUIRE_FALSE(gev.open_node_editor(999999));
    REQUIRE(host.attach_calls == 0);
}

TEST_CASE("GraphEditorView keeps a node's slot alive while its editor is open",
          "[view][graph-editor][editor][issue-11]") {
    // The reverse-order teardown that EditorAttachment's shared_ptr fix exists
    // for: remove the node (dropping the graph's slot reference) while the
    // editor is still open. With a raw slot pointer this dangled; the
    // attachment's co-ownership keeps the slot alive until the editor closes.
    SignalGraph graph;
    const NodeId id = add_fake_plugin_node(graph);
    std::weak_ptr<pulp::host::PluginSlot> weak = graph.node(id)->plugin;

    FakeWindowHost host;
    GraphEditorView gev(graph);
    gev.set_editor_host_provider([&](NodeId) { return &host; });
    REQUIRE(gev.open_node_editor(id));

    graph.remove_node(id);
    REQUIRE(weak.lock());  // the open editor co-owns the slot — not freed

    gev.close_node_editor(id);  // detaches + destroys through the still-live slot
    REQUIRE(host.detach_calls == 1);
    REQUIRE_FALSE(gev.is_editor_open(id));
    REQUIRE_FALSE(weak.lock());  // attachment was the last owner → freed cleanly
}

TEST_CASE("Graph edits survive a plugin outside history", "[view][graph-editor][editor]") {
    SignalGraph graph;
    pulp::host::CustomNodeType type;
    type.type_id = "pulp.test.events";
    type.num_input_ports = type.num_output_ports = 1;
    type.process_events = [](auto&, const auto&, int, const auto&) {};
    REQUIRE(graph.register_custom_node_type(type));
    auto a = graph.add_custom_node(type.type_id, 1, "A");
    auto b = graph.add_custom_node(type.type_id, 1, "B");
    REQUIRE(graph.connect(a, 0, b, 0));
    REQUIRE(graph.connect_graph_event({a, b}) == pulp::host::GraphEventBindingResult::Accepted);
    GraphEditorView editor(graph);
    const auto id = editor.add_gain_node_at({500, 40});
    REQUIRE(id != 0);
    REQUIRE(editor.can_undo());
    REQUIRE(add_fake_plugin_node(graph) != 0);
    editor.on_mouse_down({520, 60});
    editor.on_mouse_up({520, 60});
    REQUIRE(editor.can_undo());
    editor.on_mouse_down({420, 64});
    editor.on_mouse_up({500, 64});
    REQUIRE(graph.connections().size() == 2);
    REQUIRE(graph.connections().back().source_node == b);
    REQUIRE_FALSE(graph.connections().back().midi);
    REQUIRE(graph.connections().back().dest_node == id);
    REQUIRE(graph.graph_event_edge().has_value());
    REQUIRE(graph.graph_event_edge()->producer == a);
    REQUIRE(graph.graph_event_edge()->consumer == b);
    REQUIRE_FALSE(editor.can_undo());
    editor.on_mouse_down({520, 60});
    editor.on_mouse_drag({530, 60});
    editor.on_mouse_up({530, 60});
    REQUIRE(editor.on_key_event({.key = pulp::view::KeyCode::left}));
    REQUIRE(editor.node_position(id).x == 509);
    REQUIRE(editor.copy_selection());
    REQUIRE(editor.paste_at({800, 40}));
    REQUIRE(editor.add_gain_node_at({1000, 40}) != 0);
    REQUIRE_FALSE(editor.can_undo());
}
