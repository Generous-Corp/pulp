// pulp::vellum::Editor's first-frame settle: attach presents and returns, and
// one main-thread task then evaluates the root's pending document, runs its
// settle rounds back to back and presents again. Headless: a recording host
// stands in for Vellum's, and a recording dispatcher backend holds the task
// until the test runs it.

#include <catch2/catch_test_macros.hpp>
#include <pulp/events/main_thread_dispatcher.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/vellum/editor.hpp>
#include <vellum/view/scripted_editor_session.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

class Processor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor descriptor;
        descriptor.bundle_id = "test.vellum.first-frame-settle";
        descriptor.name = "First-frame settle";
        return descriptor;
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
};

class Context final : public pulp::format::EditorContext {
  public:
    explicit Context(pulp::format::ParamPort& port) : port_(port) {}
    pulp::format::ParamPort& params() override { return port_; }
    pulp::format::VisualPort* visuals() override { return nullptr; }
    bool request_resize(const pulp::format::EditorSize&) override { return false; }
    bool host_action(const pulp::format::HostActionRequest&) override { return false; }
    pulp::format::EditorHostKind host_kind() const override {
        return pulp::format::EditorHostKind::plugin;
    }

  private:
    pulp::format::ParamPort& port_;
};

// A document that is pending at attach and owes `rounds_owed` settle rounds
// once evaluated. Every call is counted, so a test can tell what ran when.
class Session final : public ::vellum::view::ScriptedEditorSession {
  public:
    bool pending = true;
    int rounds_owed = 3;
    int loads = 0;
    int polls = 0;
    bool document_load_pending() const noexcept override { return pending; }
    bool borrows_root(const ::vellum::view::View&) const noexcept override { return false; }
    bool poll(std::string* = nullptr) override {
        ++polls;
        if (!pending && rounds_owed > 0)
            --rounds_owed;
        return true;
    }
    bool settling() const noexcept override { return !pending && rounds_owed > 0; }
    bool complete_pending_load(std::string* = nullptr) override {
        ++loads;
        pending = false;
        return true;
    }
    void release_root() noexcept override {}
    void set_host_kind(std::string) override {}
    void attach_gpu_surface(::vellum::render::GpuSurface*) override {}
};

Session* g_session = nullptr;  // the session the next root offers
int g_idle_calls = 0;

class Root final : public ::vellum::view::View {
  public:
    Root(pulp::vellum::EditorEnv&, pulp::format::Processor&) {}
    pulp::format::ViewSize editor_view_size() const { return {}; }
    void editor_opened() {}
    void editor_idle() {
        ++g_idle_calls;
        if (g_session != nullptr)
            (void)g_session->poll();
    }
    void editor_closing() {}
    ::vellum::view::ScriptedEditorSession* editor_first_frame_session() { return g_session; }
};

class Host final : public ::vellum::view::PluginViewHost {
  public:
    ::vellum::view::NativeViewHandle native_handle() override { return this; }
    void attach_to_parent(::vellum::view::NativeViewHandle parent) override {
        attached = parent == this;
    }
    bool is_attached() const noexcept override { return attached; }
    void detach() override { attached = false; }
    void repaint() override {}
    void set_size(uint32_t, uint32_t) override {}
    Size get_size() const override { return {}; }
    bool present_first_frame() override {
        ++presents;
        session_settled_at_present.push_back(g_session == nullptr || !g_session->settling());
        return true;
    }
    bool attached = false;
    int presents = 0;
    std::vector<bool> session_settled_at_present;
};

// Holds main-thread tasks until the test runs them.
struct QueuedBackend {
    std::vector<pulp::events::MainThreadDispatcher::Task> tasks;
    pulp::events::MainThreadDispatcher::Token token = 0;
    explicit QueuedBackend(bool install = true) {
        if (!install)
            return;
        pulp::events::MainThreadDispatcher::Backend backend;
        backend.post = [this](pulp::events::MainThreadDispatcher::Task task) {
            tasks.push_back(std::move(task));
            return true;
        };
        backend.is_main_thread = [] { return true; };
        token = pulp::events::MainThreadDispatcher::register_backend(std::move(backend));
    }
    ~QueuedBackend() {
        if (token != 0)
            pulp::events::MainThreadDispatcher::unregister_backend(token);
    }
    void run_all() {
        auto pending = std::move(tasks);
        tasks.clear();
        for (auto& task : pending)
            task();
    }
};

struct Fixture {
    Fixture() {
        ::vellum::view::PluginViewHost::set_factory(
            [this](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&) {
                auto result = std::make_unique<Host>();
                host = result.get();
                return result;
            });
        g_idle_calls = 0;
    }
    ~Fixture() {
        ::vellum::view::PluginViewHost::clear_factory();
        g_session = nullptr;
    }
    pulp::format::NativeParent parent() const {
        return {.kind = pulp::format::NativeParentKind::cocoa_view, .handle = host};
    }
    pulp::state::StateStore store;
    pulp::format::StateStoreParamPort port{store};
    Context context{port};
    Processor processor;
    Host* host = nullptr;
};

} // namespace

TEST_CASE("attach returns before the document settles; one main-thread task settles it",
          "[pulp-vellum][first-frame][editor]") {
    Fixture f;
    QueuedBackend backend;
    Session session;
    g_session = &session;
    pulp::vellum::Editor<Root> editor(f.context, f.processor);
    REQUIRE(f.host != nullptr);
    REQUIRE(editor.attach(f.parent()));
    // Attach presented the open frame and did not evaluate the document.
    CHECK(f.host->presents == 1);
    CHECK(session.loads == 0);
    REQUIRE(backend.tasks.size() == 1);

    backend.run_all();
    // The task evaluated the document, ran its three rounds back to back, and
    // presented the settled document.
    CHECK(session.loads == 1);
    CHECK(session.rounds_owed == 0);
    CHECK(g_idle_calls == 3);
    CHECK(f.host->presents == 2);
    CHECK(f.host->session_settled_at_present.back());
    CHECK(backend.tasks.empty());
    editor.detach();
}

TEST_CASE("a settled document queues no first-frame settle", "[pulp-vellum][first-frame][editor]") {
    Fixture f;
    QueuedBackend backend;
    Session session;
    session.pending = false;
    session.rounds_owed = 0;
    g_session = &session;
    pulp::vellum::Editor<Root> editor(f.context, f.processor);
    REQUIRE(editor.attach(f.parent()));
    CHECK(f.host->presents == 1);
    CHECK(backend.tasks.empty());
    editor.detach();
}

TEST_CASE("an editor closed before the settle runs is not touched by it",
          "[pulp-vellum][first-frame][editor]") {
    Fixture f;
    QueuedBackend backend;
    Session session;
    g_session = &session;
    {
        pulp::vellum::Editor<Root> editor(f.context, f.processor);
        REQUIRE(editor.attach(f.parent()));
        REQUIRE(backend.tasks.size() == 1);
        editor.detach();
        // Detached: the queued task belongs to an attach that has ended.
        backend.run_all();
        CHECK(session.loads == 0);
        CHECK(g_idle_calls == 0);
        REQUIRE(editor.attach(f.parent()));
        REQUIRE(backend.tasks.size() == 1);
    }
    // Destroyed: the task must not reach the freed editor.
    backend.run_all();
    CHECK(session.loads == 0);
    CHECK(g_idle_calls == 0);
}

TEST_CASE("without a main-thread backend the open keeps the idle-driven settle",
          "[pulp-vellum][first-frame][editor]") {
    Fixture f;
    QueuedBackend none(/*install=*/false);
    REQUIRE_FALSE(pulp::events::MainThreadDispatcher::has_backend());
    Session session;
    g_session = &session;
    pulp::vellum::Editor<Root> editor(f.context, f.processor);
    REQUIRE(editor.attach(f.parent()));
    // One open frame either way: attach's own, or, with the attach present
    // skipped, the one attach falls back to when it cannot queue the settle.
    CHECK(f.host->presents == 1);
    CHECK(session.loads == 0);
    editor.detach();
}
