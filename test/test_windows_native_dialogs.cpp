// The Windows asynchronous file dialog, shown for real. It opens a window, so
// it runs only with PULP_TEST_NATIVE_DIALOGS=1 (a hosted runner, not a desk).

#include <pulp/platform/dialog_session.hpp>
#include <pulp/platform/file_dialog.hpp>
#include <pulp/platform/main_thread.hpp>

#include "dialog_worker.hpp"

#include <catch2/catch_test_macros.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <objbase.h>
#include <objidl.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

using namespace pulp::platform;
using namespace std::chrono_literals;

namespace {

bool enabled() {
    char value[8] = {};
    return GetEnvironmentVariableA("PULP_TEST_NATIVE_DIALOGS", value, sizeof value) != 0;
}

// Runs this thread's messages the way a host does.
template <typename Pred> bool pump_until(Pred done, std::chrono::milliseconds limit = 30s) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        Sleep(5);
    }
    return true;
}

HWND dialog_window(const wchar_t* title) {
    const HWND window = FindWindowW(L"#32770", title);
    return window && IsWindowVisible(window) ? window : nullptr;
}

struct Owner {
    HWND window = CreateWindowExW(0, L"STATIC", L"owner", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0,
                                  400, 300, nullptr, nullptr, nullptr, nullptr);
    HWND view = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 100, 100, window,
                                nullptr, nullptr, nullptr);
    ~Owner() {
        DestroyWindow(window);
    }
};

} // namespace

TEST_CASE("open_async shows a dialog owned by the editor's window and closes on request",
          "[platform][file-dialog][windows]") {
    if (!enabled())
        SKIP("opens a window; set PULP_TEST_NATIVE_DIALOGS=1");
    Owner owner;
    MainThreadScope scope;
    int calls = 0;
    DWORD answered_on = 0;
    std::vector<std::string> got{"sentinel"};
    FileDialog::OpenRequest request;
    request.title = "Pulp open test";
    auto session =
        FileDialog::open_async(scope, owner.view, request, [&](std::vector<std::string> paths) {
            ++calls;
            answered_on = GetCurrentThreadId();
            got = std::move(paths);
        });
    REQUIRE(calls == 0);
    REQUIRE(pump_until([] { return dialog_window(L"Pulp open test") != nullptr; }));
    REQUIRE(GetWindow(dialog_window(L"Pulp open test"), GW_OWNER) == owner.window);
    REQUIRE_FALSE(IsWindowEnabled(owner.window));

    session.cancel();
    REQUIRE(pump_until([&] { return calls > 0; }));
    REQUIRE(calls == 1);
    REQUIRE(answered_on == GetCurrentThreadId());
    REQUIRE(got.empty());
    REQUIRE(dialog_window(L"Pulp open test") == nullptr);
    REQUIRE(IsWindowEnabled(owner.window));
}

TEST_CASE("a dialog cancelled before it is up still closes", "[platform][file-dialog][windows]") {
    if (!enabled())
        SKIP("opens a window; set PULP_TEST_NATIVE_DIALOGS=1");
    Owner owner;
    int calls = 0;
    MainThreadScope scope;
    FileDialog::OpenRequest request;
    request.title = "Pulp early test";
    auto session = FileDialog::open_async(scope, owner.view, request,
                                          [&](std::vector<std::string>) { ++calls; });
    session.cancel();
    REQUIRE(pump_until([&] { return calls > 0; }));
    REQUIRE(calls == 1);
    REQUIRE(dialog_window(L"Pulp early test") == nullptr);
    REQUIRE(IsWindowEnabled(owner.window));
}

TEST_CASE("destroying the scope closes the save dialog and drops the answer",
          "[platform][file-dialog][windows]") {
    if (!enabled())
        SKIP("opens a window; set PULP_TEST_NATIVE_DIALOGS=1");
    Owner owner;
    int calls = 0;
    {
        MainThreadScope scope;
        FileDialog::SaveRequest request;
        request.title = "Pulp save test";
        auto session = FileDialog::save_async(scope, owner.view, request,
                                              [&](std::optional<std::string>) { ++calls; });
        REQUIRE(pump_until([] { return dialog_window(L"Pulp save test") != nullptr; }));
        // Nothing pumps from here: the scope waits for the dialog by itself.
    }
    REQUIRE(dialog_window(L"Pulp save test") == nullptr);
    REQUIRE(IsWindowEnabled(owner.window));
    REQUIRE(calls == 0);
}

TEST_CASE("a chosen file name comes back from the save dialog",
          "[platform][file-dialog][windows]") {
    if (!enabled())
        SKIP("opens a window; set PULP_TEST_NATIVE_DIALOGS=1");
    Owner owner;
    MainThreadScope scope;
    std::optional<std::optional<std::string>> got;
    FileDialog::SaveRequest request;
    request.title = "Pulp name test";
    request.default_name = "pulp-dialog-test.wav";
    auto session = FileDialog::save_async(
        scope, owner.view, request, [&](std::optional<std::string> p) { got = std::move(p); });
    REQUIRE(pump_until([] { return dialog_window(L"Pulp name test") != nullptr; }));
    pump_until([] { return false; }, 1s); // let it finish opening
    PostMessageW(dialog_window(L"Pulp name test"), WM_COMMAND, IDOK, 0);
    REQUIRE(pump_until([&] { return got.has_value(); }));
    REQUIRE(got->has_value());
    REQUIRE((*got)->ends_with("pulp-dialog-test.wav"));
}

TEST_CASE("destroying the scope also ends the replace-the-file prompt",
          "[platform][file-dialog][windows]") {
    if (!enabled())
        SKIP("opens a window; set PULP_TEST_NATIVE_DIALOGS=1");
    const auto existing = std::filesystem::temp_directory_path() / "pulp-replace-test.wav";
    std::ofstream(existing) << "keep";
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    {
        Owner owner;
        int calls = 0;
        {
            MainThreadScope scope;
            FileDialog::SaveRequest request;
            request.title = "Pulp replace test";
            request.default_name = existing.string();
            auto session = FileDialog::save_async(scope, owner.view, request,
                                                  [&](std::optional<std::string>) { ++calls; });
            REQUIRE(pump_until([] { return dialog_window(L"Pulp replace test") != nullptr; }));
            pump_until([] { return false; }, 1s); // let it finish opening
            const HWND dialog = dialog_window(L"Pulp replace test");
            PostMessageW(dialog, WM_COMMAND, IDOK, 0);
            // The prompt disables the dialog it belongs to.
            REQUIRE(pump_until([&] { return !IsWindowEnabled(dialog); }));
            pump_until([] { return false; }, 500ms);
            REQUIRE(calls == 0);
        }
        REQUIRE(dialog_window(L"Pulp replace test") == nullptr);
        REQUIRE(IsWindowEnabled(owner.window));
        REQUIRE(calls == 0);
    }
    if (com)
        CoUninitialize();
    std::filesystem::remove(existing);
}

namespace {

// An object that lives in the main thread's apartment. IPersist has a proxy in
// every Windows, so another apartment can call it.
class MainThreadObject final : public IPersist {
  public:
    HRESULT __stdcall QueryInterface(REFIID id, void** out) override {
        if (id != __uuidof(IUnknown) && id != __uuidof(IPersist)) {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        *out = static_cast<IPersist*>(this);
        return S_OK;
    }
    ULONG __stdcall AddRef() override {
        return 2;
    }
    ULONG __stdcall Release() override {
        return 1;
    }
    HRESULT __stdcall GetClassID(CLSID* id) override {
        *id = CLSID_NULL;
        called_on = GetCurrentThreadId();
        return S_OK;
    }
    DWORD called_on = 0;
};

} // namespace

TEST_CASE("the wait for a dialog's thread answers its COM calls", "[platform][windows]") {
    REQUIRE(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)));
    MainThreadObject object;
    IStream* stream = nullptr;
    REQUIRE(SUCCEEDED(CoMarshalInterThreadInterfaceInStream(__uuidof(IPersist), &object, &stream)));
    HRESULT called = E_FAIL;
    {
        detail::DialogWorker worker([&](const detail::DialogCancelFlag& cancelled) {
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            while (!cancelled) // so the call is made during the wait
                Sleep(1);
            IPersist* proxy = nullptr;
            called = CoGetInterfaceAndReleaseStream(stream, IID_PPV_ARGS(&proxy));
            if (SUCCEEDED(called)) {
                CLSID id{};
                called = proxy->GetClassID(&id);
                proxy->Release();
            }
            CoUninitialize();
        });
    }
    REQUIRE(called == S_OK);
    REQUIRE(object.called_on == GetCurrentThreadId());
    CoUninitialize();
}
