#pragma once

#include <string>

namespace pulp::gpu_audio::detail {

/// Makes sure the process's Dawn is bootstrapped before GPU audio creates any
/// Dawn object.
///
/// In a Vellum-UI tree Dawn is Vellum's provider library, which leaves its proc
/// table to the host: nothing GPU runs until someone registers gpu-runtime's
/// native bootstrap. A plug-in's format adapter registers it with the plug-in's
/// bundle as the host creates the instance (through the runtime's plug-in
/// instance hook, which this unit installs), and the Vellum editor host does the
/// same. With no adapter, in an offline render, a test or a standalone app,
/// nobody may have, so GPU audio registers it here, without a bundle, the first
/// time it needs a device. The registry accepts the same revision again, and a
/// later bundle registration of it is accepted and records the bundle, so the
/// order does not matter. A process whose first registration is the plain one
/// has no cross-bundle version guard until a bundle registers.
///
/// Elsewhere Pulp's own device layer installs Dawn, and this does nothing.
/// Returns false with `error` set when the bootstrap was refused. Host thread.
bool ensure_provider_dawn_bootstrap(std::string* error = nullptr);

} // namespace pulp::gpu_audio::detail
