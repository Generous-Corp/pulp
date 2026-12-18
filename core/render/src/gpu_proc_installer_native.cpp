// the default Dawn proc-table installer: Dawn's native procs.
//
// This is the only device source that calls dawnProcSetProcs. GpuSurface and
// GpuCompute reach it solely through ensure_dawn_procs(), which runs it at most
// once per process and never when a host registered its own installer. A build
// configured with GPU_DAWN_PROCS_HOST_OWNED compiles no setter here at all.
#include <string>

#if defined(GPU_HAS_DAWN) && !defined(__EMSCRIPTEN__) && !defined(GPU_DAWN_PROCS_HOST_OWNED)
#define GPU_RENDER_NATIVE_DAWN_PROC_INSTALLER 1
#include "dawn/dawn_proc.h"
#include "dawn/native/DawnNative.h"
#endif

namespace pulp::render::detail {

#if !defined(GPU_DAWN_PROCS_HOST_OWNED)
bool install_native_dawn_procs(void* /*context*/, std::string* error) {
#if defined(GPU_RENDER_NATIVE_DAWN_PROC_INSTALLER)
    (void)error;
    dawnProcSetProcs(&dawn::native::GetProcs());
    return true;
#else
    // Browser Dawn links its procs directly, and a build without Dawn creates
    // no Dawn object, so there is no table to install.
    if (error != nullptr)
        *error = "this build has no native Dawn proc table";
    return false;
#endif
}
#endif

} // namespace pulp::render::detail
