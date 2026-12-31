#pragma once

// Dynamic-loader shim for Windows/POSIX parity.
//
// The host plugin loaders (`plugin_slot_{clap,vst3,lv2}.cpp`,
// `scanner_clap.cpp`) use `<dlfcn.h>` to dlopen plugin bundles. Windows
// does not ship `<dlfcn.h>`; the release-cli build broke on every v0.4.0
// and later tag because of that. This header papers over the split by
// exposing a `dlopen` / `dlsym` / `dlclose` / `dlerror` surface that
// forwards to the platform-native loader.
//
// Scope is deliberately minimal: only the symbols the host loaders
// actually call. If callers need more of POSIX `<dlfcn.h>`, extend the
// Windows branch rather than reaching for a third-party port.

#if defined(_WIN32)

#include <pulp/host/detail/plugin_path.hpp>
#include <pulp/runtime/log.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// POSIX flag constants — no-ops on Windows, kept so call sites don't
// need #ifdefs at every use.
#ifndef RTLD_LAZY
#define RTLD_LAZY 0
#endif
#ifndef RTLD_LOCAL
#define RTLD_LOCAL 0
#endif
#ifndef RTLD_NOW
#define RTLD_NOW 0
#endif

namespace pulp::host::detail {

inline void* dl_open(const char* path, int /*flags*/) {
    auto native_path = plugin_path_from_utf8(path);
    if (native_path.empty())
        return nullptr;
    native_path.make_preferred();

    // Invalid plugin probes are expected during scanning/tests. Suppress the
    // Windows loader's critical-error UI so failures return NULL promptly.
    DWORD old_error_mode = 0;
    constexpr DWORD kLoaderProbeMode =
        SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX;
    const BOOL changed_error_mode =
        ::SetThreadErrorMode(kLoaderProbeMode, &old_error_mode);

    // A plug-in can come with libraries of its own. Unlike dlopen, a plain
    // LoadLibrary does not look for them beside the plug-in.
    HMODULE module = nullptr;
    if (native_path.is_absolute()) {
        module =
            ::LoadLibraryExW(native_path.c_str(), nullptr,
                             LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (module) {
            runtime::log_debug("Loaded {} with its own folder in the search", path);
        } else if (::GetLastError() == ERROR_MOD_NOT_FOUND) {
            // That search leaves out PATH, which some plug-ins still rely on.
            module = ::LoadLibraryW(native_path.c_str());
            if (module)
                runtime::log_info("Loaded {} with the old search, which includes PATH", path);
        }
    } else {
        module = ::LoadLibraryW(native_path.c_str());
    }

    if (changed_error_mode) {
        ::SetThreadErrorMode(old_error_mode, nullptr);
    }
    return reinterpret_cast<void*>(module);
}

inline void* dl_sym(void* handle, const char* name) {
    return reinterpret_cast<void*>(
        ::GetProcAddress(reinterpret_cast<HMODULE>(handle), name));
}

inline int dl_close(void* handle) {
    // POSIX dlclose returns 0 on success; Windows FreeLibrary returns
    // non-zero on success. Normalize to POSIX.
    return ::FreeLibrary(reinterpret_cast<HMODULE>(handle)) ? 0 : -1;
}

inline const char* dl_error() {
    // Windows does not have a dlerror equivalent that returns a stable
    // thread-local string. Call sites already log the path; this stub
    // lets them keep compiling. Returning nullptr is safe — existing
    // call sites already guard with `err ? err : "unknown"`.
    return nullptr;
}

} // namespace pulp::host::detail

// POSIX-style entry points in the global namespace so call sites don't
// change.
inline void* dlopen(const char* path, int flags) {
    return ::pulp::host::detail::dl_open(path, flags);
}
inline void* dlsym(void* handle, const char* name) {
    return ::pulp::host::detail::dl_sym(handle, name);
}
inline int dlclose(void* handle) {
    return ::pulp::host::detail::dl_close(handle);
}
inline const char* dlerror() {
    return ::pulp::host::detail::dl_error();
}

#else // !_WIN32

#include <dlfcn.h>

#endif // _WIN32
