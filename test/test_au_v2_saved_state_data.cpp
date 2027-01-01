// Saved parameter data in an AU class-info dictionary must fit its declared
// counts. Each case drives the real effect, instrument and MIDI processor units.

#include "support/state_keeper_au_host.hpp"

#include <pulp/format/au_v2_adapter.hpp>
#include <pulp/format/au_v2_instrument.hpp>
#include <pulp/format/au_v2_midi_processor.hpp>
#include <pulp/format/registry.hpp>

#include <catch2/catch_template_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace pulp;
using Keeper = pulp::test::StateKeeperProcessor;

namespace {

struct Effect {
    using Unit = format::au::PulpAUEffect;
    static constexpr auto category = format::PluginCategory::Effect;
};
struct Instrument {
    using Unit = format::au::PulpAUInstrument;
    static constexpr auto category = format::PluginCategory::Instrument;
};
struct MidiProcessor {
    using Unit = format::au::PulpAUMidiProcessor;
    static constexpr auto category = format::PluginCategory::MidiEffect;
};

template <typename Adapter> struct Rig {
    format::ProcessorFactory previous = format::registered_factory();
    std::unique_ptr<typename Adapter::Unit> unit;
    Keeper* processor = nullptr;

    explicit Rig(bool initialize) {
        Keeper::category = Adapter::category;
        format::register_plugin(pulp::test::create_state_keeper_processor);
        unit = std::make_unique<typename Adapter::Unit>(nullptr);
        processor = Keeper::last;
        unit->CreateElements(); // a host's factory always does this
        if (initialize)
            REQUIRE(unit->DoInitialize() == noErr);
    }
    ~Rig() {
        unit.reset();
        format::register_plugin(previous);
        Keeper::category = format::PluginCategory::Effect;
    }
    CFMutableDictionaryRef save() {
        CFPropertyListRef saved = nullptr;
        REQUIRE(unit->SaveState(&saved) == noErr);
        auto copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0,
                                                  static_cast<CFDictionaryRef>(saved));
        CFRelease(saved);
        return copy;
    }
};

void be32(std::vector<uint8_t>& out, uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8)
        out.push_back(static_cast<uint8_t>(v >> shift));
}
// scope, element, declared count, then `entries` (id 1, value) pairs.
std::vector<uint8_t> block(uint32_t scope, uint32_t element, uint32_t declared, uint32_t entries,
                           float value = 7.0f) {
    std::vector<uint8_t> out;
    be32(out, scope);
    be32(out, element);
    be32(out, declared);
    for (uint32_t i = 0; i < entries; ++i) {
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        be32(out, Keeper::kAmount);
        be32(out, bits);
    }
    return out;
}
std::vector<uint8_t> operator+(std::vector<uint8_t> a, const std::vector<uint8_t>& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// The bytes live in a heap block of exactly their size, and CF does not copy
// them.
struct ExactData {
    std::unique_ptr<uint8_t[]> bytes;
    CFDataRef data;
    explicit ExactData(const std::vector<uint8_t>& from)
        : bytes(new uint8_t[from.size()]),
          data((std::copy(from.begin(), from.end(), bytes.get()),
                CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, bytes.get(),
                                            static_cast<CFIndex>(from.size()), kCFAllocatorNull))) {
    }
    ~ExactData() {
        CFRelease(data);
    }
};

std::vector<uint8_t> entry_bytes(CFDictionaryRef info, CFStringRef key) {
    auto data = static_cast<CFDataRef>(CFDictionaryGetValue(info, key));
    if (!data)
        return {};
    return {CFDataGetBytePtr(data), CFDataGetBytePtr(data) + CFDataGetLength(data)};
}

std::string preset_name(ausdk::AUBase& unit) {
    AUPreset preset{};
    UInt32 size = sizeof(preset);
    REQUIRE(unit.DispatchGetProperty(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0,
                                     &preset) == noErr);
    (void)size;
    char name[256] = {};
    CFStringGetCString(preset.presetName, name, sizeof(name), kCFStringEncodingUTF8);
    CFRelease(preset.presetName);
    return name;
}

// Loads `data` beside a good Pulp chunk into a unit holding other work, and
// requires the load to be refused with nothing changed.
template <typename Adapter>
void require_refused(const std::vector<uint8_t>& data, bool initialize, bool through_property) {
    Rig<Adapter> source(false);
    source.processor->work = "song";
    source.processor->set_amount(3.0f);
    auto incoming = source.save();
    CFDictionarySetValue(incoming, CFSTR("name"), CFSTR("incoming"));

    Rig<Adapter> target(initialize);
    target.processor->work = "mine";
    target.processor->set_amount(5.0f);
    target.unit->Globals()->SetParameter(Keeper::kAmount, 5.0f, true);
    const auto name_before = preset_name(*target.unit);

    ExactData exact(data);
    CFDictionarySetValue(incoming, CFSTR("data"), exact.data);
    CFPropertyListRef plist = incoming;
    const auto status =
        through_property
            ? target.unit->DispatchSetProperty(kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global,
                                               0, &plist, sizeof(plist))
            : target.unit->RestoreState(plist);
    CFRelease(incoming);

    CHECK(status == kAudioUnitErr_InvalidPropertyValue);
    CHECK(target.processor->work == "mine");
    CHECK(target.processor->amount() == 5.0f);
    CHECK(target.unit->Globals()->GetParameter(Keeper::kAmount) == 5.0f);
    CHECK(preset_name(*target.unit) == name_before);
}

template <typename Adapter> void refused_case(const std::vector<uint8_t>& data) {
    const bool initialize = GENERATE(true, false);
    const bool through_property = GENERATE(false, true);
    CAPTURE(initialize, through_property);
    require_refused<Adapter>(data, initialize, through_property);
}

} // namespace

#define CASE(name)                                                                                 \
    TEMPLATE_TEST_CASE("AU v2 saved parameter data: " name, "[au][au-v2][state][saved-data]",      \
                       Effect, Instrument, MidiProcessor)

CASE("header cut after the scope") {
    refused_case<TestType>({0, 0, 0, 0});
}
CASE("header cut before the count") {
    refused_case<TestType>({0, 0, 0, 0, 0, 0, 0, 0});
}
CASE("count larger than the entries") {
    refused_case<TestType>(block(0, 0, 4, 1));
}
CASE("count near the 32-bit limit") {
    refused_case<TestType>(block(0, 0, 0xFFFFFFFFu, 0));
}
CASE("last of several scopes cut short") {
    refused_case<TestType>(block(0, 0, 1, 1) + block(2, 0, 3, 1));
}
CASE("one trailing byte") {
    refused_case<TestType>(block(0, 0, 1, 1) + std::vector<uint8_t>{0});
}
CASE("two trailing bytes") {
    refused_case<TestType>(block(0, 0, 1, 1) + std::vector<uint8_t>{0, 0});
}
CASE("three trailing bytes") {
    refused_case<TestType>(block(0, 0, 1, 1) + std::vector<uint8_t>{0, 0, 0});
}
CASE("unknown element with a larger count than it holds") {
    refused_case<TestType>(block(0, 99, 1000, 0));
}

// `data` as the AU v3 base class writes it for one parameter. Its layout is not
// this one, so refusing it is intended.
CASE("the AU v3 parameter data layout is refused") {
    refused_case<TestType>({0, 0, 0, 0, 1, 0, 0, 0, 0x61, 0, 0, 0, 0x40, 0x40, 0xff});
}

CASE("state saved by the unit restores exactly") {
    const bool initialize = GENERATE(true, false);
    Rig<TestType> source(initialize);
    source.processor->work = "song";
    source.processor->set_amount(3.0f);
    source.unit->Globals()->SetParameter(Keeper::kAmount, 3.0f, true);
    auto first = source.save();
    REQUIRE_FALSE(entry_bytes(first, CFSTR("data")).empty());

    Rig<TestType> target(initialize);
    REQUIRE(target.unit->RestoreState(first) == noErr);
    CHECK(target.processor->work == "song");
    CHECK(target.processor->amount() == 3.0f);
    auto second = target.save();
    CHECK(CFEqual(first, second));
    CFRelease(first);
    CFRelease(second);
}

CASE("empty or absent or non-data values load as before") {
    const int form = GENERATE(0, 1, 2);
    CAPTURE(form);
    Rig<TestType> source(false);
    source.processor->work = "song";
    auto info = source.save();
    ExactData empty({});
    if (form == 0)
        CFDictionarySetValue(info, CFSTR("data"), empty.data);
    else if (form == 1)
        CFDictionaryRemoveValue(info, CFSTR("data"));
    else
        CFDictionarySetValue(info, CFSTR("data"), CFSTR("not data"));
    Rig<TestType> target(true);
    CHECK(target.unit->RestoreState(info) == noErr);
    CHECK(target.processor->work == "song");
    CFRelease(info);
}

CASE("a well-formed entry for an unknown element is skipped") {
    Rig<TestType> source(false);
    source.processor->work = "song";
    auto info = source.save();
    ExactData exact(block(0, 99, 2, 2));
    CFDictionarySetValue(info, CFSTR("data"), exact.data);
    Rig<TestType> target(true);
    CHECK(target.unit->RestoreState(info) == noErr);
    CHECK(target.processor->work == "song");
    CFRelease(info);
}

CASE("a refused load on a new unit keeps the saved plug-in state") {
    const bool legacy = GENERATE(false, true);
    CAPTURE(legacy);
    Rig<TestType> source(false);
    source.processor->work = "song";
    source.processor->set_amount(3.0f);
    auto info = source.save();
    auto chunk = entry_bytes(info, CFSTR("pulp-state-v2"));
    REQUIRE_FALSE(chunk.empty());
    const CFStringRef key = legacy ? CFSTR("pulp-state") : CFSTR("pulp-state-v2");
    if (legacy) {
        chunk = format::plugin_state_io::serialize(source.processor->state(), *source.processor);
        auto data =
            CFDataCreate(kCFAllocatorDefault, chunk.data(), static_cast<CFIndex>(chunk.size()));
        CFDictionaryRemoveValue(info, CFSTR("pulp-state-v2"));
        CFDictionarySetValue(info, key, data);
        CFRelease(data);
    }
    ExactData exact(block(0, 0, 4, 1));
    CFDictionarySetValue(info, CFSTR("data"), exact.data);

    Rig<TestType> target(false);
    CHECK(target.unit->RestoreState(info) == kAudioUnitErr_InvalidPropertyValue);
    auto saved = target.save();
    CHECK(entry_bytes(saved, key) == chunk);
    CFRelease(saved);
    CFRelease(info);
}
