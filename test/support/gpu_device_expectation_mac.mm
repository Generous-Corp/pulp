#include "gpu_device_expectation.hpp"

#import <Metal/Metal.h>

namespace pulp::test {

GpuDeviceFacts observe_os_gpu_device() {
    GpuDeviceFacts facts;
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device == nil)
            return facts;
        facts.has_device = true;
        const char* name = device.name.UTF8String;
        facts.name = name != nullptr ? name : "";
        // A virtual machine's Metal device; Dawn on it has not been measured.
        facts.paravirtual = facts.name.find("Paravirtual") != std::string::npos;
#if !__has_feature(objc_arc)
        [device release];
#endif
    }
    return facts;
}

} // namespace pulp::test
