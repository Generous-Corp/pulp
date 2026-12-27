#include "shared_io_provider_identity.hpp"

#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

// Dawn's native Metal API is not exported by Vellum's provider library, the
// device layer of a Vellum-UI tree; there the device is found by name.
#if !defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER)
#include "dawn/native/MetalBackend.h"
#endif

#include <CoreFoundation/CoreFoundation.h>
#include <cstddef>
#include <cstring>
#include <optional>
#include <string>

namespace pulp::gpu_audio::detail {
namespace {

std::string utf8_name(NSString* value) {
    if (value == nil)
        return {};
    const char* utf8 = value.UTF8String;
    return utf8 != nullptr ? std::string(utf8) : std::string{};
}

struct PciIdentity {
    std::uint64_t vendor_id = 0;
    std::uint64_t device_id = 0;
};

std::uint64_t registry_property(io_registry_entry_t entry, CFStringRef key) {
    CFTypeRef value =
        IORegistryEntrySearchCFProperty(entry, kIOServicePlane, key, kCFAllocatorDefault,
                                        kIORegistryIterateRecursively | kIORegistryIterateParents);
    if (value == nullptr || CFGetTypeID(value) != CFDataGetTypeID()) {
        if (value != nullptr)
            CFRelease(value);
        return 0;
    }
    const auto* bytes = CFDataGetBytePtr(static_cast<CFDataRef>(value));
    const auto length = CFDataGetLength(static_cast<CFDataRef>(value));
    std::uint64_t result = 0;
    if (bytes != nullptr && length >= static_cast<CFIndex>(sizeof(std::uint32_t))) {
        std::uint32_t value32 = 0;
        std::memcpy(&value32, bytes, sizeof(value32));
        result = value32;
    }
    CFRelease(value);
    return result;
}

std::optional<PciIdentity> pci_identity(id<MTLDevice> device) {
    if (device == nil || device.registryID == 0)
        return std::nullopt;
    CFMutableDictionaryRef matching = IORegistryEntryIDMatching(device.registryID);
    if (matching == nullptr)
        return std::nullopt;
    const io_registry_entry_t accelerator =
        IOServiceGetMatchingService(kIOMainPortDefault, matching);
    if (accelerator == IO_OBJECT_NULL)
        return std::nullopt;
    io_registry_entry_t parent = IO_OBJECT_NULL;
    const kern_return_t parent_status =
        IORegistryEntryGetParentEntry(accelerator, kIOServicePlane, &parent);
    IOObjectRelease(accelerator);
    if (parent_status != KERN_SUCCESS || parent == IO_OBJECT_NULL)
        return std::nullopt;
    const PciIdentity result{registry_property(parent, CFSTR("vendor-id")),
                             registry_property(parent, CFSTR("device-id"))};
    IOObjectRelease(parent);
    if (result.vendor_id == 0)
        return std::nullopt;
    return result;
}

NativeRuntimeIdentity observe_native_metal_device_impl(id<MTLDevice> device,
                                                       std::string_view selected_name,
                                                       std::uint64_t selected_vendor_id,
                                                       std::uint64_t selected_device_id) noexcept {
    if (device == nil)
        return {};
    const auto pci = pci_identity(device);
    return identify_native_metal({.name = utf8_name(device.name),
                                  .registry_id = device.registryID,
                                  .vendor_id = pci ? pci->vendor_id : 0,
                                  .device_id = pci ? pci->device_id : 0},
                                 selected_name, selected_vendor_id, selected_device_id);
}

} // namespace

NativeRuntimeIdentity observe_native_metal(std::string_view selected_name,
                                           std::uint64_t selected_vendor_id,
                                           std::uint64_t selected_device_id) noexcept {
    NativeRuntimeIdentity identity;
    @autoreleasepool {
        if (selected_vendor_id != 0x106b || selected_name.empty())
            return identity;

        // This metadata-only entry point is retained for diagnostics. An exact
        // Dawn-device pointer is used by the provider path below; enumeration
        // remains fail-closed when names are ambiguous.
        NSArray<id<MTLDevice>>* devices = MTLCopyAllDevices();
        id<MTLDevice> device = nil;
        id<MTLDevice> named = nil;
        std::size_t matches = 0;
        std::size_t names = 0;
        for (id<MTLDevice> candidate in devices) {
            if (utf8_name(candidate.name) != selected_name)
                continue;
            ++names;
            named = candidate;
            const auto pci = selected_device_id ? pci_identity(candidate) : std::nullopt;
            if (!selected_device_id || (pci && pci->device_id == selected_device_id)) {
                ++matches;
                device = candidate;
            }
        }
        // A single device of that name is still the one to judge when its
        // device ID differs or cannot be read.
        if (matches == 0 && names == 1) {
            device = named;
            matches = 1;
        }
        if (matches == 1)
            identity = observe_native_metal_device_impl(device, selected_name, selected_vendor_id,
                                                        selected_device_id);
#if !__has_feature(objc_arc)
        [devices release];
#endif
    }
    return identity;
}

NativeRuntimeIdentity observe_native_metal_device(void* dawn_device, std::string_view selected_name,
                                                  std::uint64_t selected_vendor_id,
                                                  std::uint64_t selected_device_id) noexcept {
    if (dawn_device == nullptr)
        return {};
#if defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER)
    // Without Dawn's native API the Metal device behind `dawn_device` cannot be
    // read, so it is matched by the adapter's name and PCI identity among all
    // Metal devices, which stays unresolved when two devices share them.
    return observe_native_metal(selected_name, selected_vendor_id, selected_device_id);
#else
    @autoreleasepool {
        const auto device =
            dawn::native::metal::GetMTLDevice(reinterpret_cast<WGPUDevice>(dawn_device));
        return observe_native_metal_device_impl(device, selected_name, selected_vendor_id,
                                                selected_device_id);
    }
#endif
}

} // namespace pulp::gpu_audio::detail
