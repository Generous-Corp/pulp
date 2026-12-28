// ScriptEngine — backward-compatible wrapper around JsEngine backends.
// Delegates to the selected backend (QuickJS, JSC, V8) while preserving
// the original API that WidgetBridge and all existing callers depend on.

#include <pulp/view/script_engine.hpp>

namespace pulp::view {

namespace {

// A native call from a script whose engine was closed does nothing.
NativeFunction until_closed(std::shared_ptr<std::atomic<bool>> closed, NativeFunction fn) {
    return [closed = std::move(closed), fn = std::move(fn)](const choc::value::Value* args,
                                                            size_t num_args) -> choc::value::Value {
        if (closed->load(std::memory_order_acquire))
            return {};
        return fn(args, num_args);
    };
}

} // namespace

ScriptEngine::ScriptEngine()
    : engine_(create_default_js_engine())
{
}

ScriptEngine::ScriptEngine(JsEngineType engine_type)
    : engine_(create_js_engine(engine_type))
{
}

ScriptEngine::~ScriptEngine() = default;

ScriptEngine::ScriptEngine(ScriptEngine&& other) noexcept
    : engine_(std::move(other.engine_)),
      bridge_call_counter_(std::move(other.bridge_call_counter_)), closed_(other.closed_),
      choc_context_(other.choc_context_) {}

ScriptEngine& ScriptEngine::operator=(ScriptEngine&& other) noexcept {
    if (this != &other) {
        engine_ = std::move(other.engine_);
        choc_context_ = other.choc_context_;
        bridge_call_counter_ = std::move(other.bridge_call_counter_);
        closed_ = other.closed_;
    }
    return *this;
}

choc::value::Value ScriptEngine::evaluate(const std::string& code) {
    if (closed())
        return {};
    return engine_->evaluate(code);
}

choc::value::Value ScriptEngine::evaluate_script(const std::string& code) {
    if (closed())
        return {};
    return engine_->evaluate_script(code);
}

bool ScriptEngine::supports_bounded_json_evaluation() const {
    return engine_ && engine_->supports_bounded_json_evaluation();
}

std::string ScriptEngine::evaluate_bounded_json(const std::string& code,
                                                std::size_t max_bytes) {
    if (closed())
        return {};
    return engine_->evaluate_bounded_json(code, max_bytes);
}

void ScriptEngine::run_module(const std::string& code,
                              ModuleResolver resolver,
                              ModuleCompletionHandler completion) {
    if (closed())
        return;
    engine_->run_module(code, std::move(resolver), std::move(completion));
}

void ScriptEngine::register_function(const std::string& name, NativeFunction fn) {
    engine_->register_function(name, until_closed(closed_, std::move(fn)));
}

void ScriptEngine::register_function(const std::string& name,
                                     choc::javascript::Context::NativeFunction fn) {
    // Adapt CHOC's ArgumentList-based signature to Pulp's NativeFunction
    register_function(name,
                      NativeFunction([fn = std::move(fn)](const choc::value::Value* args,
                                                          size_t num_args) -> choc::value::Value {
                          choc::javascript::ArgumentList arg_list;
                          arg_list.args = args;
                          arg_list.numArgs = num_args;
                          return fn(arg_list);
                      }));
}

void ScriptEngine::register_host_object(const std::string& name, HostObjectDescriptor descriptor) {
    for (auto& method : descriptor.methods)
        method.fn = until_closed(closed_, std::move(method.fn));
    engine_->register_host_object(name, std::move(descriptor));
}

void ScriptEngine::register_promise_function(const std::string& name, NativePromiseFunction fn) {
    engine_->register_promise_function(name, until_closed(closed_, std::move(fn)));
}

choc::value::Value ScriptEngine::invoke(std::string_view name) {
    if (closed())
        return {};
    return engine_->invoke(name);
}

void ScriptEngine::set_log_callback(LogCallback callback) {
    engine_->set_log_callback(std::move(callback));
}

void ScriptEngine::pump_message_loop() {
    if (closed())
        return;
    engine_->pump_message_loop();
}

bool ScriptEngine::set_memory_limit(std::size_t bytes) {
    return engine_ && engine_->set_memory_limit(bytes);
}

bool ScriptEngine::supports_interrupt() const {
    return engine_ && engine_->supports_interrupt();
}

void ScriptEngine::request_interrupt() {
    if (engine_) engine_->request_interrupt();
}

bool ScriptEngine::clear_pending_interrupt() {
    return engine_ ? engine_->clear_pending_interrupt() : true;
}

ScriptEngine::operator bool() const {
    return engine_ && engine_->is_valid();
}

JsEngineType ScriptEngine::engine_type() const {
    return engine_ ? engine_->type() : JsEngineType::quickjs;
}

std::string ScriptEngine::runtime_version() const {
    return engine_ ? engine_->runtime_version() : std::string{};
}

std::string ScriptEngine::provider_kind() const {
    return engine_ ? engine_->provider_kind() : std::string{};
}

std::string ScriptEngine::provider_path() const {
    return engine_ ? engine_->provider_path() : std::string{};
}

std::string ScriptEngine::expected_runtime_version() const {
    return engine_ ? engine_->expected_runtime_version() : std::string{};
}

JsEngine& ScriptEngine::engine() {
    return *engine_;
}

const JsEngine& ScriptEngine::engine() const {
    return *engine_;
}

} // namespace pulp::view
