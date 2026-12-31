#pragma once

// The AU v2 host for check_state_keeper(): effect, instrument and MIDI processor
// units are driven the same way, except that an effect renders from its input.

#include "state_keeper_scenarios.hpp"

#include <pulp/format/au_v2_adapter.hpp>

#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <string_view>
#include <type_traits>

namespace pulp::test {

/// An AU v2 unit whose saved Pulp bytes a test reads and writes. The rest of the
/// class info comes from another instance of the same unit.
template <typename Unit> struct StateKeeperAuHost {
    Unit unit{nullptr};
    StateKeeperProcessor* processor = StateKeeperProcessor::last;
    CFStringRef key = CFSTR("pulp-state-v2");

    static CFDictionaryRef class_info(Unit& from) {
        CFPropertyListRef saved = nullptr;
        REQUIRE(from.SaveState(&saved) == noErr);
        REQUIRE(saved != nullptr);
        return static_cast<CFDictionaryRef>(saved);
    }
    std::vector<uint8_t> save() {
        CFPropertyListRef saved = nullptr;
        if (unit.SaveState(&saved) != noErr) {
            CHECK(saved == nullptr);
            return {};
        }
        auto info = static_cast<CFDictionaryRef>(saved);
        const bool compact = CFDictionaryContainsKey(info, CFSTR("pulp-state-v2"));
        // A load prefers the compact entry, so a save must write only one.
        CHECK(compact != static_cast<bool>(CFDictionaryContainsKey(info, CFSTR("pulp-state"))));
        key = compact ? CFSTR("pulp-state-v2") : CFSTR("pulp-state");
        auto data = static_cast<CFDataRef>(CFDictionaryGetValue(info, key));
        REQUIRE(data != nullptr);
        const auto* begin = CFDataGetBytePtr(data);
        std::vector<uint8_t> bytes(begin, begin + CFDataGetLength(data));
        CFRelease(info);
        return bytes;
    }
    /// Bytes go back under the key they came from: only the envelope is legacy.
    OSStatus load(const std::vector<uint8_t>& bytes) {
        const std::string_view magic = "PLST";
        const bool envelope =
            bytes.size() >= magic.size() && std::equal(magic.begin(), magic.end(), bytes.begin());
        const CFStringRef as = envelope ? CFSTR("pulp-state") : CFSTR("pulp-state-v2");
        Unit other{nullptr};
        CFDictionaryRef base = class_info(other);
        CFMutableDictionaryRef info = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, base);
        CFRelease(base);
        CFDictionaryRemoveValue(info, CFSTR("pulp-state-v2"));
        CFDataRef data =
            CFDataCreate(kCFAllocatorDefault, bytes.data(), static_cast<CFIndex>(bytes.size()));
        CFDictionarySetValue(info, as, data);
        CFRelease(data);
        const OSStatus result = unit.RestoreState(info);
        CFRelease(info);
        return result;
    }
    void tell_host() {
        unit.publish_state_dirty();
    }
    void play() {
        AudioStreamBasicDescription format{};
        format.mSampleRate = 48000.0;
        format.mFormatID = kAudioFormatLinearPCM;
        format.mFormatFlags =
            kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved;
        format.mBytesPerPacket = sizeof(float);
        format.mFramesPerPacket = 1;
        format.mBytesPerFrame = sizeof(float);
        format.mChannelsPerFrame = 2;
        format.mBitsPerChannel = 32;
        constexpr UInt32 kFrames = 64;
        unit.CreateElements();
        constexpr bool effect = std::is_same_v<Unit, format::au::PulpAUEffect>;
        if constexpr (effect)
            REQUIRE(unit.Input(0).SetStreamFormat(format) == noErr);
        REQUIRE(unit.Output(0).SetStreamFormat(format) == noErr);
        UInt32 max_frames = kFrames;
        REQUIRE(unit.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                         kAudioUnitScope_Global, 0, &max_frames,
                                         sizeof(max_frames)) == noErr);
        REQUIRE(unit.DoInitialize() == noErr);
        AudioUnitRenderActionFlags flags = 0;
        if constexpr (effect) {
            float silence[2][kFrames] = {}, rendered[2][kFrames] = {};
            struct StereoBufferList {
                AudioBufferList list;
                AudioBuffer extra[1];
            } input{}, output{};
            input.list.mNumberBuffers = output.list.mNumberBuffers = 2;
            for (int c = 0; c < 2; ++c) {
                input.list.mBuffers[c] = {1, sizeof(silence[c]), silence[c]};
                output.list.mBuffers[c] = {1, sizeof(rendered[c]), rendered[c]};
            }
            REQUIRE(unit.ProcessBufferLists(flags, input.list, output.list, kFrames) == noErr);
        } else {
            AudioTimeStamp timestamp{};
            timestamp.mFlags = kAudioTimeStampSampleTimeValid;
            REQUIRE(unit.Render(flags, timestamp, kFrames) == noErr);
        }
        unit.DoCleanup();
    }
};

} // namespace pulp::test
