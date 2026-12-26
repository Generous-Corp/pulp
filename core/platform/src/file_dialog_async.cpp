// Asynchronous file dialogs: routing (async backend, then native panel) and
// one-shot delivery through the caller's MainThreadScope. The panels
// themselves live in platform/{mac,win,linux}.

#include <pulp/platform/file_dialog.hpp>

#include "dialog_internal.hpp"

#include <filesystem>
#include <mutex>
#include <system_error>
#include <utility>

namespace pulp::platform {

namespace {

std::mutex g_async_mutex;
FileDialog::AsyncBackend g_async_backend;
bool g_async_installed = false;

bool async_backend(FileDialog::AsyncBackend& out) {
    std::lock_guard<std::mutex> lock(g_async_mutex);
    if (!g_async_installed)
        return false;
    out = g_async_backend;
    return true;
}

// Finish `state` with `empty` when nothing could be shown; otherwise keep the
// closer and tie the dialog to the scope.
template <typename Result>
DialogSession settle(MainThreadScope& scope,
                     const std::shared_ptr<detail::DialogSessionState>& state,
                     const std::function<void(Result)>& finish, Result empty) {
    if (!state->close) {
        finish(std::move(empty));
        return DialogSession(state);
    }
    detail::bind_to_scope(scope, state);
    return DialogSession(state);
}

// Whether a completion can reach the main thread through `scope`. Without that
// (a Linux program with no registered HostRunLoop) a dialog on another thread
// would run the caller's completion there, so the call blocks instead.
bool can_post(MainThreadScope& scope) {
    return scope.handle().post([] {});
}

std::vector<std::string> one(std::optional<std::string> path) {
    if (!path)
        return {};
    return {std::move(*path)};
}

// The blocking dialogs, which show nothing until a host installs a backend.
std::vector<std::string> open_blocking(MainThreadScope& scope, const FileDialog::OpenRequest& r) {
    if (!scope.handle().alive())
        return {}; // being destroyed, not merely without a loop
    if (r.choose_files)
        return r.multiple ? FileDialog::open_files(r.title, r.filters, r.default_path)
                          : one(FileDialog::open_file(r.title, r.filters, r.default_path));
    if (r.choose_directories)
        return r.multiple ? FileDialog::choose_folders(r.title, r.default_path)
                          : one(FileDialog::choose_folder(r.title, r.default_path));
    return {};
}

std::optional<std::string> save_blocking(MainThreadScope& scope, const FileDialog::SaveRequest& r) {
    if (!scope.handle().alive())
        return std::nullopt;
    return FileDialog::save_file(r.title, r.filters, r.default_path, r.default_name);
}

} // namespace

std::pair<std::optional<std::string>, std::string> detail::copy_to_chosen(const std::string& source,
                                                                          std::string destination) {
    const auto utf8 = [](const std::string& s) {
        return std::filesystem::path(std::u8string(s.begin(), s.end()));
    };
    std::error_code ec;
    std::filesystem::copy_file(utf8(source), utf8(destination),
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec)
        return {std::nullopt, ec.message()};
    return {std::move(destination), {}};
}

void FileDialog::set_async_backend(AsyncBackend backend) {
    std::lock_guard<std::mutex> lock(g_async_mutex);
    g_async_backend = std::move(backend);
    g_async_installed = true;
}

void FileDialog::clear_async_backend() {
    std::lock_guard<std::mutex> lock(g_async_mutex);
    g_async_backend = {};
    g_async_installed = false;
}

bool FileDialog::has_async_backend() {
    std::lock_guard<std::mutex> lock(g_async_mutex);
    return g_async_installed;
}

std::vector<std::string> FileDialog::content_type_ids_for(const std::vector<FileFilter>& filters) {
    return detail::native_content_type_ids(filters);
}

DialogSession FileDialog::open_async(MainThreadScope& scope, NativeViewHandle parent,
                                     OpenRequest request,
                                     std::function<void(std::vector<std::string>)> done) {
    using Result = std::vector<std::string>;
    auto state = std::make_shared<detail::DialogSessionState>();
    auto finish = detail::make_finisher<Result>(scope, state, std::move(done));

    AsyncBackend backend;
    if (async_backend(backend)) {
        if (backend.open) {
            backend.open(request, [finish](Result paths) { finish(std::move(paths)); });
            auto cancel = backend.cancel;
            state->close = [cancel, finish] {
                if (cancel)
                    cancel();
                finish({});
            };
        }
        return settle<Result>(scope, state, finish, {});
    }
    if (!can_post(scope)) {
        finish(open_blocking(scope, request));
        return DialogSession(state);
    }
    state->off_main_thread = true;
    state->close = detail::present_native_open(
        parent, request, [finish](Result paths) { finish(std::move(paths)); });
    return settle<Result>(scope, state, finish, {});
}

DialogSession FileDialog::save_async(MainThreadScope& scope, NativeViewHandle parent,
                                     SaveRequest request,
                                     std::function<void(std::optional<std::string>)> done) {
    using Result = std::optional<std::string>;
    auto state = std::make_shared<detail::DialogSessionState>();
    auto finish = detail::make_finisher<Result>(scope, state, std::move(done));

    AsyncBackend backend;
    if (async_backend(backend)) {
        if (backend.save) {
            backend.save(request, [finish](Result path) { finish(std::move(path)); });
            auto cancel = backend.cancel;
            state->close = [cancel, finish] {
                if (cancel)
                    cancel();
                finish(std::nullopt);
            };
        }
        return settle<Result>(scope, state, finish, std::nullopt);
    }
    if (!can_post(scope)) {
        finish(save_blocking(scope, request));
        return DialogSession(state);
    }
    state->off_main_thread = true;
    state->close = detail::present_native_save(
        parent, request, std::nullopt,
        [finish](Result path, std::string) { finish(std::move(path)); });
    return settle<Result>(scope, state, finish, std::nullopt);
}

DialogSession
FileDialog::save_copy_async(MainThreadScope& scope, NativeViewHandle parent,
                            std::string source_path, SaveRequest request,
                            std::function<void(std::optional<std::string>, std::string)> done) {
    using Result = std::pair<std::optional<std::string>, std::string>;
    auto state = std::make_shared<detail::DialogSessionState>();
    std::function<void(Result)> unpack = [done = std::move(done)](Result r) {
        if (done)
            done(std::move(r.first), std::move(r.second));
    };
    auto finish = detail::make_finisher<Result>(scope, state, std::move(unpack));

    AsyncBackend backend;
    if (async_backend(backend)) {
        // A host backend chooses the destination; the copy is ours.
        if (backend.save) {
            backend.save(request, [finish, source_path](std::optional<std::string> path) {
                if (!path) {
                    finish({std::nullopt, {}});
                    return;
                }
                finish(detail::copy_to_chosen(source_path, std::move(*path)));
            });
            auto cancel = backend.cancel;
            state->close = [cancel, finish] {
                if (cancel)
                    cancel();
                finish({std::nullopt, {}});
            };
        }
        return settle<Result>(scope, state, finish, {std::nullopt, {}});
    }
    if (!can_post(scope)) {
        auto path = save_blocking(scope, request);
        finish(path ? detail::copy_to_chosen(source_path, std::move(*path)) : Result{});
        return DialogSession(state);
    }
    state->off_main_thread = true;
    state->close =
        detail::present_native_save(parent, request, std::move(source_path),
                                    [finish](std::optional<std::string> path, std::string error) {
                                        finish({std::move(path), std::move(error)});
                                    });
    return settle<Result>(scope, state, finish, {std::nullopt, {}});
}

} // namespace pulp::platform
