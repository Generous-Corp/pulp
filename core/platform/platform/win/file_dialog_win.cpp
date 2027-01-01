// Windows native file dialogs via the Vista+ IFileDialog COM API.
//
// Windows previously had no file_dialog impl — calls fell through to the
// backend-routed stub and returned "no selection". This provides a real
// backend (IFileOpenDialog / IFileSaveDialog) installed via
// FileDialog::install_native_backend() (the standalone host calls that at
// startup), mirroring the Linux xdg-desktop-portal backend. COM is initialized
// per call (apartment-threaded) and torn down after, so the dialog works
// regardless of the caller's COM state.
//
// Supported operations, matching the Linux portal backend: open one/many, save
// with a suggested name, and choose-folder. File-type filters and a preselected
// folder are not wired yet, but the dialog works without them. CLSIDs/IIDs are
// resolved with __uuidof / IID_PPV_ARGS so we don't depend on the named GUID
// constants in uuid.lib; only ole32 is linked.

#include "../../src/dialog_internal.hpp"
#include "../../src/dialog_worker.hpp"

#include <pulp/platform/file_dialog.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commctrl.h>   // TDM_CLICK_BUTTON
#include <shobjidl.h>   // IFileDialog, IFileOpenDialog, IShellItem(Array)

#include <pulp/platform/win/text_convert.hpp>

#include <optional>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::platform {

namespace {

// Per-call apartment-threaded COM init. IFileDialog::Show needs a
// single-threaded apartment, so a thread already in another apartment mode
// (RPC_E_CHANGED_MODE) is refused instead of being driven from the wrong one.
// CoUninitialize is paired only with a successful initialization.
struct ComInit {
    HRESULT hr;
    ComInit() {
        hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    }
    ~ComInit() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
    bool usable() const {
        return win_text::sta_init_usable(hr);
    }
};

std::wstring utf8_to_utf16(const std::string& s) {
    return win_text::to_wide(s);
}

std::string utf16_to_utf8(const wchar_t* w) {
    return win_text::from_wide(w);
}

// Filesystem path of a shell item, or nullopt for non-filesystem items.
std::optional<std::string> item_path(IShellItem* item) {
    if (!item) return std::nullopt;
    PWSTR psz = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz)) || !psz) return std::nullopt;
    std::string p = utf16_to_utf8(psz);
    CoTaskMemFree(psz);
    if (p.empty()) return std::nullopt;
    return p;
}

// What one dialog shows and, for an asynchronous one, how it is closed early.
struct DialogSpec {
    bool save = false;
    std::string title;
    FILEOPENDIALOGOPTIONS options = 0; // added to the common ones
    std::string default_name;
    HWND owner = nullptr;
    const detail::DialogCancelFlag* cancelled = nullptr;
};

// The dialog this thread shows, for the timer that closes it. IFileDialog
// belongs to its thread, so another thread can only leave a flag for it.
thread_local const DialogSpec* t_spec = nullptr;
thread_local IFileDialog* t_dialog = nullptr;

void CALLBACK close_if_cancelled(HWND, UINT, UINT_PTR, DWORD) {
    if (!t_dialog || !t_spec->cancelled->load(std::memory_order_relaxed))
        return;
    HWND own = nullptr;
    IOleWindow* window = nullptr;
    if (SUCCEEDED(t_dialog->QueryInterface(IID_PPV_ARGS(&window))) && window) {
        window->GetWindow(&own);
        window->Release();
    }
    if (!own || !IsWindowVisible(own))
        return; // not up yet; the next tick tries again
    // A prompt on top, such as "replace the existing file?", has a loop of its
    // own and disables the dialog. Answer No to it first.
    if (!IsWindowEnabled(own)) {
        EnumThreadWindows(
            GetCurrentThreadId(),
            [](HWND top, LPARAM dialog) -> BOOL {
                wchar_t name[16] = {};
                GetClassNameW(top, name, 16);
                if (top != reinterpret_cast<HWND>(dialog) && IsWindowVisible(top) &&
                    std::wstring_view(name) == L"#32770") {
                    PostMessageW(top, TDM_CLICK_BUTTON, IDNO, 0); // a task dialog
                    PostMessageW(top, WM_COMMAND, IDNO, 0);       // a message box
                    PostMessageW(top, WM_CLOSE, 0, 0);            // one that can be cancelled
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(own));
        return;
    }
    // Press Cancel. IFileDialog::Close returns S_OK here but leaves an open
    // dialog, or one that showed a prompt, on the screen.
    PostMessageW(own, WM_COMMAND, IDCANCEL, 0);
}

// Shows one dialog and returns the chosen paths, empty when it was cancelled.
std::vector<std::string> run_dialog(const DialogSpec& spec) {
    ComInit com;
    if (!com.usable())
        return {};
    IFileDialog* dlg = nullptr;
    const HRESULT made =
        CoCreateInstance(spec.save ? __uuidof(FileSaveDialog) : __uuidof(FileOpenDialog), nullptr,
                         CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg));
    if (FAILED(made) || !dlg)
        return {};

    FILEOPENDIALOGOPTIONS opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | spec.options | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
    if (!spec.title.empty())
        dlg->SetTitle(utf8_to_utf16(spec.title).c_str());
    if (!spec.default_name.empty())
        dlg->SetFileName(utf8_to_utf16(spec.default_name).c_str());

    UINT_PTR timer = 0;
    if (spec.cancelled) {
        t_spec = &spec;
        t_dialog = dlg;
        timer = SetTimer(nullptr, 0, 50, close_if_cancelled);
    }
    const HRESULT shown = dlg->Show(spec.owner);
    if (timer != 0)
        KillTimer(nullptr, timer);
    t_dialog = nullptr;
    t_spec = nullptr;

    std::vector<std::string> out;
    const auto take = [&out](IShellItem* item) {
        if (auto path = item_path(item))
            out.push_back(std::move(*path));
        if (item)
            item->Release();
    };
    IFileOpenDialog* open = nullptr;
    if (FAILED(shown)) {
        // Cancelled, or it could not be shown: nothing was chosen.
    } else if (spec.save) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)))
            take(item);
    } else if (SUCCEEDED(dlg->QueryInterface(IID_PPV_ARGS(&open))) && open) {
        IShellItemArray* items = nullptr;
        if (SUCCEEDED(open->GetResults(&items)) && items) {
            DWORD count = 0;
            items->GetCount(&count);
            for (DWORD i = 0; i < count; ++i) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(items->GetItemAt(i, &item)))
                    take(item);
            }
            items->Release();
        }
        open->Release();
    }
    dlg->Release();
    return out;
}

std::optional<std::string> first(std::vector<std::string> paths) {
    if (paths.empty())
        return std::nullopt;
    return std::move(paths.front());
}

// The top-level window an editor's view belongs to, which the dialog disables
// while it is up.
HWND owner_of(NativeViewHandle view) {
    const HWND window = static_cast<HWND>(view);
    return IsWindow(window) ? GetAncestor(window, GA_ROOT) : nullptr;
}

}  // namespace

FileDialog::Backend make_win_file_dialog_backend() {
    FileDialog::Backend backend;

    backend.open_file = [](const std::string& title, const std::vector<FileFilter>&,
                           const std::string&) { return first(run_dialog({.title = title})); };
    backend.open_files = [](const std::string& title, const std::vector<FileFilter>&,
                            const std::string&) {
        return run_dialog({.title = title, .options = FOS_ALLOWMULTISELECT});
    };
    backend.save_file = [](const std::string& title, const std::vector<FileFilter>&,
                           const std::string&, const std::string& default_name) {
        return first(run_dialog({.save = true, .title = title, .default_name = default_name}));
    };
    backend.choose_folder = [](const std::string& title, const std::string&) {
        return first(run_dialog({.title = title, .options = FOS_PICKFOLDERS}));
    };
    backend.choose_folders = [](const std::string& title, const std::string&) {
        return run_dialog({.title = title, .options = FOS_PICKFOLDERS | FOS_ALLOWMULTISELECT});
    };
    return backend;
}

FileDialog::SaveCopyBackend make_win_file_dialog_save_copy_backend() {
    return [](const std::string& source,
                           const std::string& title,
                           const std::vector<FileFilter>&,
                           const std::string&,
                           const std::string& default_name,
                           std::string* error) -> std::optional<std::string> {
        (void)source; (void)title; (void)default_name;
        if (error) {
            *error = "atomic save-copy with filters is not supported by this Windows backend";
        }
        return std::nullopt;
    };
}

std::function<void()>
detail::present_native_open(NativeViewHandle parent, const FileDialog::OpenRequest& request,
                            std::function<void(std::vector<std::string>)> respond) {
    if (!request.choose_files && !request.choose_directories)
        return {};
    DialogSpec spec{.title = request.title, .owner = owner_of(parent)};
    if (request.multiple)
        spec.options |= FOS_ALLOWMULTISELECT;
    if (!request.choose_files)
        spec.options |= FOS_PICKFOLDERS;
    return DialogWorker::closer([spec = std::move(spec), respond = std::move(respond)](
                                    const DialogCancelFlag& cancelled) mutable {
        spec.cancelled = &cancelled;
        respond(run_dialog(spec));
    });
}

std::function<void()>
detail::present_native_save(NativeViewHandle parent, const FileDialog::SaveRequest& request,
                            std::optional<std::string> copy_source,
                            std::function<void(std::optional<std::string>, std::string)> respond) {
    DialogSpec spec{.save = true,
                    .title = request.title,
                    .default_name = request.default_name,
                    .owner = owner_of(parent)};
    return DialogWorker::closer(
        [spec = std::move(spec), source = std::move(copy_source),
         respond = std::move(respond)](const DialogCancelFlag& cancelled) mutable {
            spec.cancelled = &cancelled;
            auto chosen = first(run_dialog(spec));
            if (!chosen || !source) {
                respond(std::move(chosen), {});
                return;
            }
            auto [path, error] = copy_to_chosen(*source, std::move(*chosen));
            respond(std::move(path), std::move(error));
        });
}

}  // namespace pulp::platform
