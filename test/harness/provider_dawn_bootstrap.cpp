// A test binary that creates a GpuCompute directly, without GPU audio, is its
// own host. On Vellum's provider library (a Vellum-UI tree) a host registers
// gpu-runtime's native Dawn bootstrap before creating any GPU object, so such a
// binary does it here, before its first test. GPU audio's own entry points do
// it themselves and need nothing from here.

#if defined(PULP_TEST_DAWN_FROM_PROVIDER)
#include <gpu_runtime/dawn_native_bootstrap.hpp>

#include <cstdio>
#include <string>

namespace {

const bool registered = [] {
    std::string error;
    const bool ok = gpu_runtime::register_native_dawn_bootstrap({}, &error);
    if (!ok)
        std::fprintf(stderr, "test Dawn bootstrap refused: %s\n", error.c_str());
    return ok;
}();

} // namespace
#endif
