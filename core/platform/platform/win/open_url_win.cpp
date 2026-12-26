// Opens a link in the user's default browser or mail client.

#include "../../src/dialog_internal.hpp"

#include <pulp/platform/win/text_convert.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <objbase.h>
#include <shellapi.h>

namespace pulp::platform::detail {

bool native_open_url(const std::string& url) {
    // The shell may hand the link to a COM extension, which needs an
    // apartment. A thread already in another mode is usable as it is.
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    const std::wstring wide = win_text::to_wide(url);
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof info;
    // No error box: the caller gets the result. NOASYNC because the calling
    // thread may not pump messages after this returns.
    info.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    info.lpVerb = L"open";
    info.lpFile = wide.c_str();
    info.nShow = SW_SHOWNORMAL;
    const bool opened = ShellExecuteExW(&info) != FALSE;

    if (SUCCEEDED(com))
        CoUninitialize();
    return opened;
}

} // namespace pulp::platform::detail
