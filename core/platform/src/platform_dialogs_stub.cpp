// Platforms without native asynchronous dialogs, alerts or a URL opener.
// Windows and Linux have their own file dialogs and URL opener (platform/win,
// platform/linux) and take only the alert, menu and content-type stubs here:
// every backend reports that it cannot show anything, and the common code
// delivers the empty or "unavailable" result: posted on platforms with a
// main-thread backend, inline on those without one.

#include "dialog_internal.hpp"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

// macOS defines these in platform/mac; compiling the stub there would
// duplicate the symbols.
#if !defined(__APPLE__) || (defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE)

namespace pulp::platform::detail {

std::function<void()> present_native_alert(NativeViewHandle, const AlertRequest&,
                                           const AlertButtonPlan&, std::function<void(long)>) {
    return {};
}

#if !defined(_WIN32) && (!defined(__linux__) || defined(__ANDROID__))
std::function<void()> present_native_open(NativeViewHandle, const FileDialog::OpenRequest&,
                                          std::function<void(std::vector<std::string>)>) {
    return {};
}

std::function<void()>
present_native_save(NativeViewHandle, const FileDialog::SaveRequest&, std::optional<std::string>,
                    std::function<void(std::optional<std::string>, std::string)>) {
    return {};
}

bool native_open_url(const std::string&) {
    return false;
}
#endif

std::function<void()> present_native_menu(MainThreadScope&, const MenuAnchor&, MenuModel,
                                          MenuPlacement, std::function<void(std::optional<int>)>,
                                          std::shared_ptr<void>&) {
    return {};
}

std::vector<std::string> native_content_type_ids(const std::vector<FileFilter>&) {
    return {};
}

} // namespace pulp::platform::detail

#endif
