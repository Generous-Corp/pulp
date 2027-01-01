#pragma once

// AU v2 (kAudioUnitProperty_ContextName) and AU v3 (AUAudioUnit.contextName)
// report the track as one CFString and nothing else.

#include <pulp/format/processor.hpp>

#include <AudioToolbox/AudioUnitProperties.h>
#include <CoreFoundation/CoreFoundation.h>
#include <TargetConditionals.h>

#include <algorithm>
#include <array>
#include <string>

namespace pulp::format::detail {

inline std::string utf8_from_host_string(CFStringRef text) {
    if (!text)
        return {};
    // UTF-16 units; more than enough for kMaxHostTrackStringBytes of output.
    std::array<UniChar, kMaxHostTrackStringBytes> units;
    const CFIndex count =
        std::min<CFIndex>(CFStringGetLength(text), static_cast<CFIndex>(units.size()));
    CFStringGetCharacters(text, CFRangeMake(0, count), units.data());
    static_assert(sizeof(UniChar) == sizeof(char16_t));
    return sanitize_host_string_utf16(reinterpret_cast<const char16_t*>(units.data()),
                                      static_cast<std::size_t>(count));
}

inline HostTrackInfo track_info_from_context_name(CFStringRef name) {
    HostTrackInfo info;
    if (name)
        info.name = utf8_from_host_string(name);
    return info;
}

#if !TARGET_OS_IPHONE
// kAudioUnitProperty_AUHostIdentifier. The string is only borrowed for this
// call, so it is copied here; the version number is not used.
inline OSStatus set_au_host_identifier(Processor* processor, AudioUnitScope scope, const void* data,
                                       UInt32 size) {
    if (scope != kAudioUnitScope_Global)
        return kAudioUnitErr_InvalidScope;
    if (!data || size != sizeof(AUHostVersionIdentifier))
        return kAudioUnitErr_InvalidPropertyValue;
    const auto* identifier = static_cast<const AUHostVersionIdentifier*>(data);
    if (processor)
        processor->set_host_name(utf8_from_host_string(identifier->hostName));
    return noErr;
}

inline OSStatus au_host_identifier_info(AudioUnitScope scope, UInt32& size, bool& writable) {
    if (scope != kAudioUnitScope_Global)
        return kAudioUnitErr_InvalidScope;
    size = sizeof(AUHostVersionIdentifier);
    writable = true;
    return noErr;
}
#endif

} // namespace pulp::format::detail
