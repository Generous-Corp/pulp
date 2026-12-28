#include "shared_io_provider_identity.hpp"

#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

// Dawn's native Metal API is not exported by Vellum's provider library, the
// device layer of a Vellum-UI tree.
#if !defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER)
#include "dawn/native/MetalBackend.h"
#endif
#include "webgpu/webgpu_cpp.h"

#include <CoreFoundation/CoreFoundation.h>
#include <cstring>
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

// The node that carries the PCI identity, or IO_OBJECT_NULL. The caller releases it.
io_registry_entry_t accelerator_parent(id<MTLDevice> device) {
    if (device.registryID == 0)
        return IO_OBJECT_NULL;
    CFMutableDictionaryRef matching = IORegistryEntryIDMatching(device.registryID);
    if (matching == nullptr)
        return IO_OBJECT_NULL;
    const io_registry_entry_t accelerator =
        IOServiceGetMatchingService(kIOMainPortDefault, matching);
    if (accelerator == IO_OBJECT_NULL)
        return IO_OBJECT_NULL;
    io_registry_entry_t parent = IO_OBJECT_NULL;
    const kern_return_t status =
        IORegistryEntryGetParentEntry(accelerator, kIOServicePlane, &parent);
    IOObjectRelease(accelerator);
    return status == KERN_SUCCESS ? parent : IO_OBJECT_NULL;
}

// Each ID is reported on its own: one that was read still counts when the
// other lookup gave nothing.
PciIdentity pci_identity(id<MTLDevice> device, const NativeLookupsForTesting& planted) {
    const io_registry_entry_t parent = accelerator_parent(device);
    const auto read = [&](CFStringRef key, const std::optional<std::uint64_t>& value) {
        if (value)
            return *value;
        return parent == IO_OBJECT_NULL ? std::uint64_t{0} : registry_property(parent, key);
    };
    const PciIdentity result{read(CFSTR("vendor-id"), planted.vendor_id),
                             read(CFSTR("device-id"), planted.device_id)};
    if (parent != IO_OBJECT_NULL)
        IOObjectRelease(parent);
    return result;
}

// The Metal device behind a Dawn device, using only the public WebGPU API.
// Metal draws into a layer through the device set on it, so Dawn gives a layer
// its own device when a surface is configured. This layer is new, has no device
// before that, belongs to no window and is never drawn. A configure error
// leaves it without a device; the caller holds the error scope.
id<MTLDevice> metal_device_through_surface(const wgpu::Device& device) {
    CAMetalLayer* layer = [CAMetalLayer layer];
    wgpu::SurfaceSourceMetalLayer source{};
    source.layer = (__bridge void*)layer;
    wgpu::SurfaceDescriptor descriptor{};
    descriptor.nextInChain = &source;
    const auto surface = device.GetAdapter().GetInstance().CreateSurface(&descriptor);
    if (!surface || layer.device != nil)
        return nil;
    wgpu::SurfaceConfiguration configuration{};
    configuration.device = device;
    configuration.format = wgpu::TextureFormat::BGRA8Unorm;
    configuration.width = 1;
    configuration.height = 1;
    surface.Configure(&configuration);
    // The Dawn device keeps its Metal device alive past this call.
    id<MTLDevice> metal = layer.device;
    if (metal != nil)
        surface.Unconfigure();
    return metal;
}

id<MTLDevice> metal_device_behind(void* dawn_device, bool through_surface) {
#if !defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER)
    if (!through_surface)
        return dawn::native::metal::GetMTLDevice(reinterpret_cast<WGPUDevice>(dawn_device));
#else
    (void)through_surface;
#endif
    return metal_device_through_surface(wgpu::Device(reinterpret_cast<WGPUDevice>(dawn_device)));
}

} // namespace

NativeRuntimeIdentity observe_native_metal_device(void* dawn_device, std::string_view selected_name,
                                                  std::uint64_t selected_vendor_id,
                                                  std::uint64_t selected_device_id,
                                                  const NativeLookupsForTesting& planted) noexcept {
    if (dawn_device == nullptr)
        return {};
    @autoreleasepool {
        id<MTLDevice> device =
            planted.no_device ? nil : metal_device_behind(dawn_device, planted.through_surface);
        if (device == nil)
            return {};
        const auto pci = pci_identity(device, planted);
        return identify_native_metal(
            {.name = planted.name ? *planted.name : utf8_name(device.name),
             .registry_id = planted.registry_id ? *planted.registry_id : device.registryID,
             .vendor_id = pci.vendor_id,
             .device_id = pci.device_id},
            selected_name, selected_vendor_id, selected_device_id);
    }
}

} // namespace pulp::gpu_audio::detail
