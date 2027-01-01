// Linux file dialogs via xdg-desktop-portal.
//
// The desktop portal (org.freedesktop.portal.Desktop, FileChooser
// interface) is the toolkit-agnostic way to raise a native file picker on
// modern Linux desktops (GNOME/KDE/sandboxed Flatpak alike). We talk to it
// over the session bus using the runtime-dlopen `pulp::platform::DBus`
// client — so there is NO build-time libdbus-dev dependency, mirroring the
// libudev approach. When libdbus or the portal service is unavailable every
// call honest-fails (nullopt / {}) so the JS bridge can distinguish "user
// cancelled" from "platform unsupported".
//
// Supported operations: open one/many files, save with a suggested name, and
// choose a folder. File-type filters and a pre-selected folder are not wired
// through this minimal DBus client yet; the dialog still works without them
// and shows all files / the portal's default folder.
//
// This is a real built-in backend (like file_dialog_mac.mm), not a
// host-registered one: make_linux_portal_backend() is referenced from
// file_dialog_stub.cpp's lazy installer, which both forces this TU to link
// (no static-init-stripping) and registers the backend on first use when
// libdbus is loadable. A host can still override via FileDialog::set_backend.

#include "../../src/dialog_internal.hpp"
#include "../../src/dialog_worker.hpp"

#include <pulp/platform/dbus.hpp>
#include <pulp/platform/file_dialog.hpp>

#include <map>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace pulp::platform {

namespace {

// Run a FileChooser request and return the selected local paths (empty on any
// failure / cancel). `method` is "OpenFile" or "SaveFile".
std::vector<std::string> run_chooser(
    const std::string& method,
    const std::string& title,
    const std::map<std::string, std::string>& str_options,
    const std::map<std::string, bool>& bool_options) {
    DBus bus;
    auto reply = bus.file_chooser(method, title, str_options, bool_options);
    if (!reply || reply->response != 0) return {};  // no portal / cancelled
    std::vector<std::string> paths;
    paths.reserve(reply->uris.size());
    for (const auto& uri : reply->uris) paths.push_back(file_uri_to_path(uri));
    return paths;
}

// ── Asynchronous dialogs ─────────────────────────────────────────────────
// DBus::file_chooser() above cannot be interrupted and gives up after two
// minutes. A dialog in an editor stays up as long as the user likes and closes
// with the editor, so this drives the request itself.

constexpr const char* kPortal = "org.freedesktop.portal.Desktop";
constexpr const char* kRequest = "org.freedesktop.portal.Request";

// (u response, a{sv} results), where results["uris"] is an array of strings.
// Empty unless the response is 0, which means that the user chose something.
std::vector<std::string> read_response(DBus::Reader& args) {
    unsigned code = 2;
    DBus::Reader results;
    if (!args.read_uint32(code) || code != 0 || !args.recurse(results))
        return {};
    std::vector<std::string> paths;
    do {
        DBus::Reader entry, value, uris;
        std::string key, uri;
        if (!results.recurse(entry) || !entry.read_string(key))
            break;
        if (key != "uris" || !entry.recurse(value) || !value.recurse(uris))
            continue;
        while (uris.read_string(uri))
            paths.push_back(file_uri_to_path(uri));
    } while (results.next());
    return paths;
}

std::vector<std::string> run_chooser_until(const detail::DialogCancelFlag& cancelled,
                                           const std::string& method, const std::string& title,
                                           const std::map<std::string, bool>& flags,
                                           const std::string& default_name) {
    DBus bus;
    if (!bus.connect_session())
        return {};
    // Subscribed before the call, because the answer may come before its reply
    // names the request. Nothing is delivered until dispatch() below.
    std::map<std::string, std::vector<std::string>> answers;
    if (bus.add_signal_handler(kRequest, "Response",
                               [&](const std::string& path, const std::string&, const std::string&,
                                   DBus::Reader& args) { answers[path] = read_response(args); }) ==
        0)
        return {};

    std::string request;
    const bool asked = bus.call_method(
        kPortal, "/org/freedesktop/portal/desktop", "org.freedesktop.portal.FileChooser", method,
        [&](DBus::Writer& args) {
            args.append_string(""); // no parent window
            args.append_string(title);
            auto options = args.open_array("{sv}");
            auto list = args.sub(options);
            const auto add = [&](const std::string& key, const char* signature, auto append) {
                auto entry = list.open_dict_entry();
                auto pair = list.sub(entry);
                pair.append_string(key);
                auto variant = pair.open_variant(signature);
                auto value = pair.sub(variant);
                append(value);
                pair.close_container(variant);
                list.close_container(entry);
            };
            for (const auto& [key, on] : flags)
                add(key, "b", [on = on](DBus::Writer& w) { w.append_bool(on); });
            if (!default_name.empty())
                add("current_name", "s", [&](DBus::Writer& w) { w.append_string(default_name); });
            args.close_container(options);
        },
        [&](DBus::Reader& reply) { reply.read_string(request); }, 10000);
    if (!asked || request.empty())
        return {};

    while (answers.find(request) == answers.end()) {
        if (cancelled.load(std::memory_order_relaxed)) {
            bus.call_method(kPortal, request, kRequest, "Close", nullptr, nullptr, 1000);
            return {};
        }
        if (!bus.dispatch(50))
            return {}; // the bus went away
    }
    return answers[request];
}

}  // namespace

std::function<void()>
detail::present_native_open(NativeViewHandle, const FileDialog::OpenRequest& request,
                            std::function<void(std::vector<std::string>)> respond) {
    if (!request.choose_files && !request.choose_directories)
        return {};
    std::map<std::string, bool> flags;
    if (request.multiple)
        flags["multiple"] = true;
    if (!request.choose_files)
        flags["directory"] = true;
    return DialogWorker::closer([title = request.title, flags = std::move(flags),
                                 respond = std::move(respond)](const DialogCancelFlag& cancelled) {
        respond(run_chooser_until(cancelled, "OpenFile", title, flags, {}));
    });
}

std::function<void()>
detail::present_native_save(NativeViewHandle, const FileDialog::SaveRequest& request,
                            std::optional<std::string> copy_source,
                            std::function<void(std::optional<std::string>, std::string)> respond) {
    return DialogWorker::closer([title = request.title, name = request.default_name,
                                 source = std::move(copy_source),
                                 respond = std::move(respond)](const DialogCancelFlag& cancelled) {
        auto chosen = run_chooser_until(cancelled, "SaveFile", title, {}, name);
        if (chosen.empty()) {
            respond(std::nullopt, {});
        } else if (!source) {
            respond(std::move(chosen.front()), {});
        } else {
            auto [path, error] = copy_to_chosen(*source, std::move(chosen.front()));
            respond(std::move(path), std::move(error));
        }
    });
}

// Build the portal-backed FileDialog backend. Pure factory — no global state,
// no locking — so the stub can call it while holding its own backend mutex.
FileDialog::Backend make_linux_portal_backend() {
    FileDialog::Backend backend;

    backend.open_file = [](const std::string& title,
                           const std::vector<FileFilter>&,
                           const std::string&) -> std::optional<std::string> {
        auto paths = run_chooser("OpenFile", title, {}, {});
        if (paths.empty()) return std::nullopt;
        return paths.front();
    };

    backend.open_files = [](const std::string& title,
                            const std::vector<FileFilter>&,
                            const std::string&) -> std::vector<std::string> {
        return run_chooser("OpenFile", title, {}, {{"multiple", true}});
    };

    backend.save_file = [](const std::string& title,
                           const std::vector<FileFilter>&,
                           const std::string&,
                           const std::string& default_name)
        -> std::optional<std::string> {
        std::map<std::string, std::string> opts;
        if (!default_name.empty()) opts["current_name"] = default_name;
        auto paths = run_chooser("SaveFile", title, opts, {});
        if (paths.empty()) return std::nullopt;
        return paths.front();
    };
    backend.choose_folder = [](const std::string& title,
                               const std::string&) -> std::optional<std::string> {
        auto paths = run_chooser("OpenFile", title, {}, {{"directory", true}});
        if (paths.empty()) return std::nullopt;
        return paths.front();
    };
    backend.choose_folders = [](const std::string& title,
                                const std::string&) -> std::vector<std::string> {
        return run_chooser("OpenFile", title, {}, {{"directory", true}, {"multiple", true}});
    };
    return backend;
}

FileDialog::SaveCopyBackend make_linux_portal_save_copy_backend() {
    return [](const std::string& source,
                           const std::string& title,
                           const std::vector<FileFilter>&,
                           const std::string&,
                           const std::string& default_name,
                           std::string* error) -> std::optional<std::string> {
        // A portal grant covers the selected document, not a sibling staging
        // file. Until this backend owns a GIO replace-contents bridge, refuse
        // before showing a chooser that could never complete the operation.
        (void)source; (void)title; (void)default_name;
        if (error) *error = "atomic save-copy is not supported by this portal backend";
        return std::nullopt;
    };
}

}  // namespace pulp::platform
