// SPDX-License-Identifier: MIT
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <filesystem>

namespace pulp::test_fixtures {

inline constexpr wchar_t kProviderFilename[] = L"pulp-test-vellum-provider.dll";
inline constexpr char kProviderMarkerExport[] = "pulp_test_vellum_provider_marker";
inline constexpr unsigned kProviderMarkerParam = 2;
using ProviderMarker = int (*)();

inline std::filesystem::path module_path(HMODULE module) {
    wchar_t path[32768];
    const auto length = ::GetModuleFileNameW(module, path, sizeof(path) / sizeof(path[0]));
    if (length == 0 || length >= sizeof(path) / sizeof(path[0]))
        return {};
    return std::filesystem::path(path, path + length);
}

inline std::filesystem::path module_path_for_address(const void* address) {
    HMODULE module = nullptr;
    if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                  GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCWSTR>(address), &module))
        return {};
    return module_path(module);
}

class WindowsProvider {
  public:
    WindowsProvider() {
        // A plain import can be satisfied by a DLL with this base name that
        // another plug-in already loaded. Resolve the sibling of this image.
        static const int image_anchor = 0;
        const auto image = module_path_for_address(&image_anchor);
        if (!image.empty())
            module_ = ::LoadLibraryW((image.parent_path() / kProviderFilename).c_str());
    }

    WindowsProvider(const WindowsProvider&) = delete;
    WindowsProvider& operator=(const WindowsProvider&) = delete;
    ~WindowsProvider() {
        if (module_)
            ::FreeLibrary(module_);
    }

    int marker() const {
        const auto query =
            module_
                ? reinterpret_cast<ProviderMarker>(::GetProcAddress(module_, kProviderMarkerExport))
                : nullptr;
        return query ? query() : 0;
    }

  private:
    HMODULE module_ = nullptr;
};

} // namespace pulp::test_fixtures
