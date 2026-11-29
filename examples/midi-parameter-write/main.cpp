#include <pulp/midi/parameter_write.hpp>

#include <iomanip>
#include <iostream>

int main() {
    using namespace pulp::midi;

    constexpr auto write = MidiParameterWrite::encode({
        .kind = MidiParameterKind::kNonRegistered,
        .channel = 2,
        .parameter = 0x1234,
        .value = 0x2345,
        .width = MidiParameterValueWidth::k14Bit,
    });
    static_assert(write.size() == 4);
    static_assert(write[0] == MidiParameterWrite::Message{0xB2, 0x63, 0x24});
    static_assert(write[1] == MidiParameterWrite::Message{0xB2, 0x62, 0x34});
    static_assert(write[2] == MidiParameterWrite::Message{0xB2, 0x06, 0x46});
    static_assert(write[3] == MidiParameterWrite::Message{0xB2, 0x26, 0x45});

    std::cout << std::uppercase << std::hex << std::setfill('0');
    for (const auto packet : write) {
        std::cout << std::setw(2) << static_cast<unsigned>(packet[0]) << ' ' << std::setw(2)
                  << static_cast<unsigned>(packet[1]) << ' ' << std::setw(2)
                  << static_cast<unsigned>(packet[2]) << '\n';
    }
    return std::cout.flush() ? 0 : 1;
}
