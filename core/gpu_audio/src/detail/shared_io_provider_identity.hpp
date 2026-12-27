#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace pulp::gpu_audio {
// Defined in gpu_audio_types.hpp. Declared opaquely so this private
// header stays free of the public include path (the slot-ledger tests compile
// production sources without it).
enum class GpuAudioProvider : std::uint8_t;
} // namespace pulp::gpu_audio

namespace pulp::gpu_audio::detail {

// Identity observed directly from the native graphics runtime. This is a
// private qualification seam: adapter metadata and environment labels never
// populate it. The revision is owned by the native observer (for Metal this
// is the selected device's immutable registry identity), while the Dawn
// provider revision remains separate in SharedIoProviderIdentity.
struct NativeRuntimeIdentity {
    bool authenticated = false;
    // The native device was read and is not the selected adapter. Distinct from
    // an unauthenticated value without it, which only means nothing was proven.
    bool contradicted = false;
    std::string name;
    std::string backend;
    std::string revision;
    std::uint64_t registry_id = 0;
    std::uint64_t vendor_id = 0;
    std::uint64_t device_id = 0;
};

inline bool same_backend(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.empty() || rhs.empty() || lhs.size() != rhs.size())
        return false;
    const auto lower_ascii = [](unsigned char value) constexpr {
        return value >= 'A' && value <= 'Z' ? static_cast<unsigned char>(value + ('a' - 'A'))
                                            : value;
    };
    for (std::size_t index = 0; index < lhs.size(); ++index) {
        if (lower_ascii(static_cast<unsigned char>(lhs[index])) !=
            lower_ascii(static_cast<unsigned char>(rhs[index])))
            return false;
    }
    return true;
}

inline bool native_runtime_identity_matches_adapter(const NativeRuntimeIdentity& native,
                                                    std::string_view adapter_name,
                                                    std::string_view adapter_backend,
                                                    std::uint64_t adapter_vendor_id,
                                                    std::uint64_t adapter_device_id) noexcept {
    if (!native.authenticated || native.registry_id == 0 || native.name.empty() ||
        native.revision.empty() || native.name != adapter_name ||
        !same_backend(native.backend, adapter_backend))
        return false;
    if (native.vendor_id != 0 && native.vendor_id != adapter_vendor_id)
        return false;
    return native.device_id == adapter_device_id;
}

// What the macOS observer read from one Metal device. A zero ID means the
// IORegistry gave none.
struct ObservedMetalDevice {
    std::string name;
    std::uint64_t registry_id = 0;
    std::uint64_t vendor_id = 0;
    std::uint64_t device_id = 0;
};

// Any value that was read and differs from the adapter's is a contradiction,
// whatever else is missing. A value that was not read proves nothing: the
// registry entry, its parent and each property are separate lookups that can
// fail. Such a device stays unauthenticated; the provider may run, but nothing
// that needs a native identity accepts it.
inline NativeRuntimeIdentity identify_native_metal(const ObservedMetalDevice& observed,
                                                   std::string_view adapter_name,
                                                   std::uint64_t adapter_vendor_id,
                                                   std::uint64_t adapter_device_id) {
    constexpr std::uint64_t kAppleVendor = 0x106b;
    NativeRuntimeIdentity native;
    const auto differs = [](std::uint64_t seen, std::uint64_t reported) {
        return seen != 0 && reported != 0 && seen != reported;
    };
    const bool named = !observed.name.empty() && !adapter_name.empty();
    if ((named && observed.name != adapter_name) ||
        differs(observed.vendor_id, adapter_vendor_id) ||
        differs(observed.device_id, adapter_device_id)) {
        native.contradicted = true;
        return native;
    }
    // Both sides must report the same device ID, or both none.
    if (!named || adapter_vendor_id != kAppleVendor || observed.registry_id == 0 ||
        observed.device_id != adapter_device_id ||
        (observed.device_id != 0 && observed.vendor_id == 0))
        return native;
    native.authenticated = true;
    native.name = observed.name;
    native.backend = "Metal";
    native.registry_id = observed.registry_id;
    char digits[16];
    const auto hex = std::to_chars(digits, digits + sizeof digits, observed.registry_id, 16);
    native.revision = "metal-registry-";
    native.revision.append(digits, hex.ptr);
    native.vendor_id = observed.vendor_id;
    native.device_id = observed.device_id;
    return native;
}

// The provider refuses a device that is provably not the adapter. A device that
// could not be observed is allowed and reported as unauthenticated.
inline bool native_runtime_allows_adapter(const NativeRuntimeIdentity& native,
                                          std::string_view adapter_name,
                                          std::string_view adapter_backend,
                                          std::uint64_t adapter_vendor_id,
                                          std::uint64_t adapter_device_id) noexcept {
    if (native.contradicted)
        return false;
    return !native.authenticated ||
           native_runtime_identity_matches_adapter(native, adapter_name, adapter_backend,
                                                   adapter_vendor_id, adapter_device_id);
}

// Test-only: each value replaces one lookup of the observer. Finding the device,
// collecting what was read and judging it still run as in production.
struct NativeLookupsForTesting {
    bool no_device = false;
    // Find the device the way a Vellum-UI tree does.
    bool through_surface = false;
    std::optional<std::string> name;
    std::optional<std::uint64_t> registry_id;
    std::optional<std::uint64_t> vendor_id;
    std::optional<std::uint64_t> device_id;
};

// Read the native device that Dawn actually created and compare it with the
// selected adapter. The opaque handle is a WGPUDevice so this private header
// stays free of Dawn and Objective-C types. A device that cannot be reached from
// the handle, and a platform without an observer, give an unauthenticated value;
// a similar device found another way is never evidence. The caller holds an
// error scope and drops the result when the scope caught an error.
NativeRuntimeIdentity
observe_native_metal_device(void* dawn_device, std::string_view selected_name,
                            std::uint64_t selected_vendor_id, std::uint64_t selected_device_id,
                            const NativeLookupsForTesting& planted = {}) noexcept;

// Host/quiescent-only identity of the provider that owns a prepared shared-I/O
// session. A false authenticated value is fail-closed and is never physical
// acceptance evidence.
struct SharedIoProviderIdentity {
    // Which provider implementation reports this identity. Each provider sets
    // its own kind; nothing downstream infers it from the node type.
    GpuAudioProvider provider = GpuAudioProvider{}; // GpuAudioProvider::Unknown
    bool authenticated = false;
    std::string provider_revision;
    std::string adapter_name;
    std::string adapter_backend;
    std::uint64_t adapter_vendor_id = 0;
    std::uint64_t adapter_device_id = 0;
    bool native_runtime_authenticated = false;
    std::string native_runtime_name;
    std::string native_runtime_backend;
    // Valid only until the machine reboots. It binds a live device and must
    // never be used to match saved data.
    std::uint64_t native_runtime_registry_id = 0;
    // Zero when the native runtime reports no PCI device ID.
    std::uint64_t native_runtime_device_id = 0;
};

// How far a provider identity reaches. A provider can authenticate itself and
// its adapter while no independent source for the native runtime exists at
// its boundary; that is an unavailable qualification, not a failed one, and a
// physical qualification reports it as a typed skip.
enum class SharedIoProviderIdentityGate : std::uint8_t {
    Authenticated,
    NativeRuntimeUnavailable,
    Unauthenticated,
};

inline SharedIoProviderIdentityGate
gate_shared_io_provider_identity(const SharedIoProviderIdentity& identity) noexcept {
    if (!identity.authenticated)
        return SharedIoProviderIdentityGate::Unauthenticated;
    return identity.native_runtime_authenticated
               ? SharedIoProviderIdentityGate::Authenticated
               : SharedIoProviderIdentityGate::NativeRuntimeUnavailable;
}

// Provider-owned execution capabilities.  These are deliberately semantic
// facts used by the private realtime seam; they contain no Dawn, WebGPU, or
// native-device types.  A provider that cannot authenticate a capability must
// leave it false so diagnostics and admission remain fail-closed.
struct SharedIoProviderCapabilities {
    bool imported_host_pointer = false;
    bool ordered_causal_state = false;
    bool completion_service = false;
    bool device_loss_recovery = false;
    bool gpu_timestamps = false;
    // Explicit admission bit for callers that require a realtime-safe
    // execution provider. Host CPU fallbacks and diagnostic providers leave
    // this false, even when they provide ordered completion service.
    bool realtime_safe = false;
};

} // namespace pulp::gpu_audio::detail
