#pragma once

// An editor-host contract editor that records every call, for format adapter
// tests: each test drives the adapter's own editor API and asserts what it
// became in the contract. One global log and one global config, reset by the
// test, so a factory a processor owns needs no wiring to the test.

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <pthread.h>
#endif

#include <pulp/events/main_thread_dispatcher.hpp>
#include <pulp/format/editor_automation_requests.hpp>
#include <pulp/format/editor_host.hpp>
#include "manual_snap_timer.hpp"

#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <string_view>
#include <vector>

namespace pulp::test_support {

/// Everything the contract editors did, in order.
struct ContractEditorLog {
    std::vector<std::string> calls;
    void* parent_handle = nullptr;
    format::EditorContext* context = nullptr;
    int live = 0;
    /// Editors built for EditorRole::settings.
    int settings_created = 0;
    /// Editors built with a context that answered
    /// `editor_offscreen_extension_id`, and editors built with one that did not.
    int offscreen_editors = 0;
    int presentable_editors = 0;
    /// The host kind each editor's context reported when it was built.
    std::vector<format::EditorHostKind> host_kinds;
    int idles = 0;
    int editor_idles = 0;
    int settings_idles = 0;
    std::vector<format::EditorRole> detached_roles;
    double last_scale = 0.0;
    /// Attach, detach, invalidate and destruction calls made off the main
    /// thread (always 0 where the main thread cannot be told apart).
    int off_main_thread_calls = 0;
    /// Editors that detached or were invalidated after the processor that owns
    /// their factory was destroyed.
    int closed_after_owner = 0;
    /// The parameter's value right after ContractEditorConfig::write_on_close
    /// wrote it; unset until an editor closes with that set.
    std::optional<float> value_written_on_close;
    /// The result of a request_resize() made from inside set_size() (see
    /// ContractEditorConfig::resize_inside_set_size); unset until one is made.
    std::optional<bool> nested_resize_result;

    bool saw(const std::string& call) const {
        for (const auto& c : calls)
            if (c == call)
                return true;
        return false;
    }
};

/// How the next editors and factories behave.
struct ContractEditorConfig {
    bool attach_succeeds = true;
    bool fixed_size = false;
    /// Declare only a preferred size: no bounds, no aspect (a ViewSize default).
    bool default_hints = false;
    /// Declare bounds but no aspect ratio.
    bool free_aspect = false;
    /// adjust_size() returns the proposal unchanged (the Editor default), so
    /// the session alone enforces the hints.
    bool identity_adjust = false;
    bool factory_builds_editor = true;
    bool factory_supports_editor = true;
    /// Also offer and build EditorRole::settings editors.
    bool factory_supports_settings = false;
    std::function<void(format::EditorRole)> on_create;
    std::function<void(format::EditorRole)> on_detach;
    std::function<void(format::EditorRole)> on_attach;
    std::function<void()> on_offer_key;
    std::function<void(format::EditorRole)> on_set_size;
    /// Called from idle() with the editor's role and context.
    std::function<void(format::EditorRole, format::EditorContext&)> on_idle;
    /// Whether the editor offers EditorAutomation::capture_png().
    bool captures_frames = true;
    /// Whether its automation also implements EditorAutomationRequests.
    bool automation_requests = false;
    /// Ask the host for a larger size from inside set_size(), the way an
    /// editor reacting to a resize might.
    bool resize_inside_set_size = false;
    /// set_size() refuses every size (the editor keeps its own).
    bool refuse_set_size = false;
    /// The size a new editor starts at (inside the 200x150 to 800x600 hints).
    format::EditorSize initial_size{400, 300, 1.0};
    std::optional<format::ViewSize> size_hints_override;
    /// Write 0 to this parameter while closing, as a momentary button does when
    /// the press it still holds is cancelled.
    std::optional<state::ParamID> write_on_close;
};

inline ContractEditorLog& contract_log() {
    static ContractEditorLog log;
    return log;
}
inline void note_editor_thread() {
#if defined(__APPLE__)
    if (pthread_main_np() == 0)
        ++contract_log().off_main_thread_calls;
#endif
}
inline ContractEditorConfig& contract_config() {
    static ContractEditorConfig config;
    return config;
}
inline void reset_contract_recording() {
    contract_log() = {};
    contract_config() = {};
}

/// A one-pixel PNG: the frame RecordingContractEditor reports it captured.
inline const std::vector<std::uint8_t>& recorded_frame_png() {
    static const std::vector<std::uint8_t> png = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48,
        0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00,
        0x00, 0x1F, 0x15, 0xC4, 0x89, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x44, 0x41, 0x54, 0x78,
        0x9C, 0x63, 0xF8, 0xCF, 0xC0, 0xF0, 0x1F, 0x00, 0x05, 0x00, 0x01, 0xFF, 0x89, 0x99,
        0x3D, 0x1D, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};
    return png;
}

class RecordingAutomation final : public format::EditorAutomation {
  public:
    bool capture_png(std::vector<std::uint8_t>& png) override {
        contract_log().calls.push_back("capture");
        png = recorded_frame_png();
        return true;
    }
    // Echoes the query back; an empty query is refused.
    bool observe(std::string_view query_json, std::string& reply_json) override {
        contract_log().calls.push_back("observe");
        if (query_json.empty())
            return false;
        reply_json = "{\"echo\":" + std::string(query_json) + "}";
        return true;
    }
    // Accepts {"type":"click"} and refuses anything else with a reason.
    bool inject_input(std::string_view request_json, std::string& error) override {
        contract_log().calls.push_back("inject");
        if (request_json == "{\"type\":\"click\"}")
            return true;
        error = "recording editor refuses " + std::string(request_json);
        return false;
    }
};

/// The same automation with the status-reporting form as well. A query of
/// {"what":"tree"} and a {"type":"click"} input succeed; the request "throw"
/// throws, to stand for a failure inside the editor; any other query is an
/// unknown request and any other input misses.
class RecordingAutomationRequests final : public format::EditorAutomation,
                                          public format::EditorAutomationRequests {
  public:
    bool capture_png(std::vector<std::uint8_t>& png) override {
        png = recorded_frame_png();
        return true;
    }
    format::AutomationResult observe_request(std::string_view query_json) override {
        contract_log().calls.push_back("observe-request");
        if (query_json == "throw")
            throw std::runtime_error("recording editor threw");
        if (query_json == "{\"what\":\"tree\"}")
            return format::AutomationResult::success("{\"schema\":\"recording\"}");
        return format::AutomationResult::failure(format::AutomationStatus::unknown_request,
                                                 "recording editor knows only the tree");
    }
    format::AutomationResult input_request(std::string_view request_json) override {
        contract_log().calls.push_back("input-request");
        if (request_json == "throw")
            throw std::runtime_error("recording editor threw");
        if (request_json == "{\"type\":\"click\"}")
            return format::AutomationResult::success("{\"hit\":{\"id\":\"recorded\"}}");
        return format::AutomationResult::failure(format::AutomationStatus::missed,
                                                 "recording editor: nothing there");
    }
};

/// 400x300 preferred, 200x150 to 800x600, holds 4:3, refuses anything under
/// 200x150, forwards Space and consumes every other key.
class RecordingContractEditor : public format::Editor {
  public:
    /// `owner` expires with the factory, a member of the processor.
    explicit RecordingContractEditor(format::EditorContext& context, format::EditorRole role,
                                     std::weak_ptr<const void> owner)
        : role_(role), context_(context), owner_(std::move(owner)) {
        contract_log().context = &context;
        ++contract_log().live;
        contract_log().host_kinds.push_back(context.host_kind());
        if (context.query_extension(format::editor_offscreen_extension_id) != nullptr)
            ++contract_log().offscreen_editors;
        else
            ++contract_log().presentable_editors;
        size_ = contract_config().initial_size;
    }
    ~RecordingContractEditor() override {
        note_editor_thread();
        --contract_log().live;
        contract_log().calls.push_back("destroyed");
    }

    bool supports_parent(format::NativeParentKind kind) const override {
        return kind != format::NativeParentKind::none;
    }
    bool attach(const format::NativeParent& parent) override {
        note_editor_thread();
        contract_log().calls.push_back(parent.kind == format::NativeParentKind::cocoa_view
                                           ? "attach:cocoa_view"
                                           : "attach:other");
        contract_log().parent_handle = parent.handle;
        if (contract_config().on_attach)
            contract_config().on_attach(role_);
        return contract_config().attach_succeeds;
    }
    void detach() override {
        note_editor_thread();
        contract_log().calls.push_back("detach");
        note_close();
        contract_log().detached_roles.push_back(role_);
        if (contract_config().on_detach)
            contract_config().on_detach(role_);
    }
    void invalidate() override {
        note_editor_thread();
        contract_log().calls.push_back("invalidate");
        note_close();
    }
    format::EditorSize size() const override {
        return size_;
    }
    bool set_size(const format::EditorSize& size) override {
        if (contract_config().refuse_set_size)
            return false;
        if (size.width < 200 || size.height < 150)
            return false;
        size_ = size;
        if (contract_config().resize_inside_set_size && contract_log().context != nullptr &&
            !contract_log().nested_resize_result) {
            contract_log().nested_resize_result = contract_log().context->request_resize(
                {size.width + 20, size.height + 20, size.scale});
        }
        contract_log().last_scale = size.scale;
        contract_log().calls.push_back("set_size:" + std::to_string(size.width) + "x" +
                                       std::to_string(size.height));
        if (contract_config().on_set_size)
            contract_config().on_set_size(role_);
        return true;
    }
    format::ViewSize size_hints() const override {
        if (const auto& hints = contract_config().size_hints_override)
            return *hints;
        format::ViewSize hints;
        hints.preferred_width = 400;
        hints.preferred_height = 300;
        hints.min_width = 200;
        hints.min_height = 150;
        hints.max_width = 800;
        hints.max_height = 600;
        hints.aspect_ratio = contract_config().free_aspect ? 0.0 : 4.0 / 3.0;
        if (contract_config().default_hints) {
            hints.min_width = hints.min_height = 0;
            hints.max_width = hints.max_height = 0;
            hints.aspect_ratio = 0.0;
        }
        if (contract_config().fixed_size) {
            hints.min_width = hints.max_width = 400;
            hints.min_height = hints.max_height = 300;
        }
        return hints;
    }
    format::EditorSize adjust_size(const format::EditorSize& proposed) const override {
        if (contract_config().identity_adjust)
            return proposed;
        format::EditorSize adjusted = proposed;
        adjusted.height = proposed.width * 3 / 4;
        return adjusted;
    }
    void idle() override {
        ++contract_log().idles;
        if (role_ == format::EditorRole::settings)
            ++contract_log().settings_idles;
        else
            ++contract_log().editor_idles;
        if (contract_config().on_idle)
            contract_config().on_idle(role_, context_);
    }
    void visibility_changed(bool visible) override {
        contract_log().calls.push_back(visible ? "visible:on" : "visible:off");
    }
    void focus_changed(bool focused) override {
        contract_log().calls.push_back(focused ? "focus:on" : "focus:off");
    }
    format::EditorAutomation* automation() override {
        if (!contract_config().captures_frames)
            return nullptr;
        if (contract_config().automation_requests)
            return &automation_requests_;
        return &automation_;
    }
    format::KeyDisposition offer_key(const format::EditorKeyEvent& event) override {
        if (contract_config().on_offer_key)
            contract_config().on_offer_key();
        if (event.key == format::EditorKey::space) {
            contract_log().calls.push_back("offer:space");
            return format::KeyDisposition::forward;
        }
        contract_log().calls.push_back("offer:char");
        return format::KeyDisposition::consumed;
    }

  private:
    void note_close() {
        if (owner_.expired())
            ++contract_log().closed_after_owner;
        if (const auto id = contract_config().write_on_close) {
            context_.params().set(*id, 0.0f);
            contract_log().value_written_on_close = context_.params().get(*id);
        }
    }

    format::EditorRole role_;
    format::EditorContext& context_;
    std::weak_ptr<const void> owner_;
    format::EditorSize size_{400, 300, 1.0};
    RecordingAutomation automation_;
    RecordingAutomationRequests automation_requests_;
};

class RecordingContractFactory final : public format::EditorFactory {
  public:
    bool supports(format::EditorRole role) const override {
        if (role == format::EditorRole::settings)
            return contract_config().factory_supports_settings;
        return role == format::EditorRole::editor && contract_config().factory_supports_editor;
    }
    std::unique_ptr<format::Editor> create(format::Processor&, format::EditorContext& context,
                                           format::EditorRole role) override {
        if (!supports(role) || !contract_config().factory_builds_editor)
            return nullptr;
        if (role == format::EditorRole::settings)
            ++contract_log().settings_created;
        if (contract_config().on_create)
            contract_config().on_create(role);
        return std::make_unique<RecordingContractEditor>(context, role, alive_);
    }

  private:
    std::shared_ptr<const int> alive_ = std::make_shared<int>(0);
};

/// Unset an environment variable for a scope.
class ScopedEnvUnset {
  public:
    explicit ScopedEnvUnset(const char* name) : name_(name) {
        if (const char* prev = std::getenv(name))
            prev_ = std::string(prev);
#if defined(_WIN32)
        _putenv_s(name_.c_str(), "");
#else
        ::unsetenv(name_.c_str());
#endif
    }
    ~ScopedEnvUnset() {
#if defined(_WIN32)
        _putenv_s(name_.c_str(), prev_ ? prev_->c_str() : "");
#else
        if (prev_)
            ::setenv(name_.c_str(), prev_->c_str(), 1);
        else
            ::unsetenv(name_.c_str());
#endif
    }
    ScopedEnvUnset(const ScopedEnvUnset&) = delete;
    ScopedEnvUnset& operator=(const ScopedEnvUnset&) = delete;

  private:
    std::string name_;
    std::optional<std::string> prev_;
};

/// Set an environment variable for a scope, then put back what was there
/// (unset included).
class ScopedEnvSet {
  public:
    ScopedEnvSet(const char* name, const char* value) : name_(name) {
        if (const char* prev = std::getenv(name))
            prev_ = std::string(prev);
#if defined(_WIN32)
        _putenv_s(name_.c_str(), value);
#else
        ::setenv(name_.c_str(), value, 1);
#endif
    }
    ~ScopedEnvSet() {
#if defined(_WIN32)
        _putenv_s(name_.c_str(), prev_ ? prev_->c_str() : "");
#else
        if (prev_)
            ::setenv(name_.c_str(), prev_->c_str(), 1);
        else
            ::unsetenv(name_.c_str());
#endif
    }
    ScopedEnvSet(const ScopedEnvSet&) = delete;
    ScopedEnvSet& operator=(const ScopedEnvSet&) = delete;

  private:
    std::string name_;
    std::optional<std::string> prev_;
};

#if defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#define PULP_TEST_EDITOR_NEEDS_DISPLAY 1
#else
#define PULP_TEST_EDITOR_NEEDS_DISPLAY 0
#endif

/// Editors are refused in CI and headless environments, and on X11 platforms
/// without a display; a test that opens one clears those variables for its
/// scope. The recording editors never reach a display server, so a
/// placeholder DISPLAY is enough.
struct EditorEnvironment {
    ScopedEnvUnset disable_editor{"PULP_DISABLE_PLUGIN_EDITOR"};
    ScopedEnvUnset headless{"PULP_HEADLESS"};
    ScopedEnvUnset test_mode{"PULP_TEST_MODE"};
    ScopedEnvUnset ci{"CI"};
#if PULP_TEST_EDITOR_NEEDS_DISPLAY
    ScopedEnvSet display{"DISPLAY", ":99"};
    ScopedEnvUnset wayland{"WAYLAND_DISPLAY"};
#endif
};

/// The main thread's event loop, for an editor's own idle tick. On Apple
/// platforms that tick is a dispatch source on the main queue, so the loop
/// runs the real main run loop; elsewhere the tick posts through
/// MainThreadDispatcher, and the loop runs those posts from a queued backend,
/// registered after the adapter's own backend so it is the active one.
class MainLoop {
  public:
#if !defined(__APPLE__)
    MainLoop() {
        events::MainThreadDispatcher::Backend backend;
        backend.post = [this](events::Task task) {
            tasks_.push_back(std::move(task));
            return true;
        };
        backend.is_main_thread = [] { return true; };
        backend.post_after = [this](events::Task task, int) {
            tasks_.push_back(std::move(task));
            return true;
        };
        token_ = events::MainThreadDispatcher::register_backend(std::move(backend));
    }
    ~MainLoop() {
        events::MainThreadDispatcher::unregister_backend(token_);
    }
#else
    MainLoop() = default;
#endif
    MainLoop(const MainLoop&) = delete;
    MainLoop& operator=(const MainLoop&) = delete;

    /// Run the loop for about `seconds`.
    void run_for(double seconds) {
#if defined(__APPLE__)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false);
#else
        for (int i = 0; i < static_cast<int>(seconds * 100.0) + 1; ++i) {
            auto batch = std::move(tasks_);
            tasks_.clear();
            for (auto& task : batch)
                task();
        }
#endif
    }
    /// Run the loop until `done()` holds or about `seconds` pass.
    template <typename Done> bool run_until(Done done, double seconds = 2.0) {
        for (double waited = 0.0; waited < seconds; waited += 0.02) {
            if (done())
                return true;
            run_for(0.02);
        }
        return done();
    }

  private:
#if !defined(__APPLE__)
    std::vector<events::Task> tasks_;
    events::MainThreadDispatcher::Token token_ = 0;
#endif
};

} // namespace pulp::test_support
