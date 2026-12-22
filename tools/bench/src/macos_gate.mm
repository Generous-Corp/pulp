#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOKit/ps/IOPSKeys.h>
#import <IOKit/ps/IOPowerSources.h>

#include <pulp/bench/bench.hpp>

#include <cmath>

namespace pulp::bench {

void capture_macos_gate(GateReading& reading) {
    @autoreleasepool {
        NSProcessInfo* const info = [NSProcessInfo processInfo];
        const auto idle = CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateHIDSystemState,
                                                                 kCGAnyInputEventType);
        // Reject sentinel values that cannot be the age of any input event.
        if (std::isfinite(idle) && idle >= 0 && idle <= info.systemUptime)
            reading.idle_seconds = idle;

        if (CFTypeRef snapshot = IOPSCopyPowerSourcesInfo()) {
            if (CFStringRef source = IOPSGetProvidingPowerSourceType(snapshot))
                reading.ac = CFEqual(source, CFSTR(kIOPSACPowerValue));
            CFRelease(snapshot);
        }

        if (@available(macOS 12.0, *))
            reading.low_power = info.lowPowerModeEnabled;
        reading.thermal_nominal = info.thermalState == NSProcessInfoThermalStateNominal;
    }
}

} // namespace pulp::bench
