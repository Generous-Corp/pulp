#pragma once

#include "dawn_shared_io_provider.hpp"
#include "shared_io_provider_identity.hpp"
#include <pulp/gpu_audio/gpu_a2.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace pulp::gpu_audio::detail {

// Keep fault selection and physical retirement observation off the public API.
// The borrowed provider is valid only until successful release.
struct GpuA2SessionAccess {
    struct Identity {
        SharedIoProviderIdentity provider;
        std::uint64_t device_owner_generation;
        std::uint64_t epoch;
        bool configured_revision_verified;
        // Host memory is shared with the GPU instead of being staged.
        bool imported_memory;
    };

    static bool valid_weight_storage(GpuA2Kind kind, const float* data, std::size_t size) noexcept {
        return valid_gpu_a2_kind(kind) && data != nullptr && size == gpu_a2_weight_count(kind);
    }

    // A prepared owner cannot be replaced or reprime-reset under an earlier proof.
    static bool identity_current(const GpuA2Session&, const Identity&) noexcept;

    // Serialized host observation only. The copy identifies one live owner and
    // epoch. A provider can authenticate itself even in a build without a pin.
    static std::optional<Identity> provider_identity(const GpuA2Session&) noexcept;

    static GpuA2Session::CreateResult
    create(const GpuA2Session::Config&, DawnSharedIoProvider::Fault,
           DawnSharedIoProvider** observer, bool probe_position = false,
           DawnSharedIoProvider::StorageKind storage =
               DawnSharedIoProvider::StorageKind::ImportedHostPointer) noexcept;
    // Hash of the shader and layout this session would run; see
    // a2_program_sha256(). Opens no device. Empty for a refused config.
    static std::string program_sha256(const GpuA2Session::Config&);
    // The revision of the Dawn library linked here, for a calibration to match.
    // Opens no device. Empty in a build without Dawn.
    static std::string dawn_revision();
};

} // namespace pulp::gpu_audio::detail
