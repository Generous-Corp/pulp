// A MIDI input must notice when the device it is connected to goes away and
// comes back, which is what happens when the host sleeps and the OS re-creates
// its USB and Bluetooth endpoints. The endpoint object is replaced; a port
// connected to the old object receives nothing and says nothing.
//
// Drives the real CoreMIDI framework with in-process virtual endpoints, so no
// hardware is needed. Skips when no MIDI server is reachable (some sandboxes).

#include <catch2/catch_test_macros.hpp>

#include <pulp/midi/device.hpp>
#include <pulp/midi/sysex_dump.hpp>
#include <pulp/midi/ump_sysex7_reassembler.hpp>

#include <CoreMIDI/CoreMIDI.h>
#include <mach/mach_time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr SInt32 kVirtualId = 0x50554C50; // arbitrary, unlikely to collide

struct VirtualSource {
    MIDIClientRef client = 0;
    MIDIEndpointRef source = 0;

    bool create(SInt32 id = kVirtualId) {
        if (client == 0 &&
            MIDIClientCreate(CFSTR("PulpReconnectTest"), nullptr, nullptr, &client) != noErr) {
            return false;
        }
        if (MIDISourceCreateWithProtocol(client, CFSTR("Pulp Reconnect Source"), kMIDIProtocol_1_0,
                                         &source) != noErr) {
            return false;
        }
        return id == 0 || MIDIObjectSetIntegerProperty(source, kMIDIPropertyUniqueID, id) == noErr;
    }

    OSStatus destroy() {
        if (!source)
            return noErr;
        const auto status = MIDIEndpointDispose(source);
        if (status == noErr)
            source = 0;
        return status;
    }

    ~VirtualSource() {
        destroy();
        if (client)
            MIDIClientDispose(client);
    }
};

bool wait_for(const std::atomic<int>& counter, int at_least) {
    for (int i = 0; i < 200 && counter.load() < at_least; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return counter.load() >= at_least;
}

void send_note(MIDIEndpointRef source) {
    MIDIEventList list;
    MIDIEventPacket* packet = MIDIEventListInit(&list, kMIDIProtocol_1_0);
    const UInt32 word = 0x20903C64; // note on, channel 0, note 60, velocity 100
    MIDIEventListAdd(&list, sizeof(list), packet, 0, 1, &word);
    MIDIReceivedEventList(source, &list);
}

void send_sysex_packets(MIDIEndpointRef source, std::span<const MIDIMessage_64> messages,
                        std::optional<UInt32> marker = std::nullopt) {
    MIDIEventList list;
    auto* packet = MIDIEventListInit(&list, kMIDIProtocol_1_0);
    auto timestamp = mach_absolute_time();
    // CoreMIDI requires SysEx portions to be in their own event packets.
    for (const auto& message : messages) {
        const UInt32 words[] = {message.word0, message.word1};
        packet = MIDIEventListAdd(&list, sizeof(list), packet, timestamp++, 2, words);
        REQUIRE(packet);
    }
    if (marker)
        REQUIRE(MIDIEventListAdd(&list, sizeof(list), packet, timestamp, 1, &*marker));
    REQUIRE(list.numPackets == messages.size() + marker.has_value());
    REQUIRE(MIDIReceivedEventList(source, &list) == noErr);
}

std::string endpoint_id(MIDIEndpointRef source) {
    SInt32 id = 0;
    REQUIRE(MIDIObjectGetIntegerProperty(source, kMIDIPropertyUniqueID, &id) == noErr);
    REQUIRE(id != 0);
    return std::to_string(id);
}

} // namespace

TEST_CASE("CoreMIDI selected-source capture yields only complete SysEx dump frames",
          "[midi][coremidi][sysex][backup]") {
    using pulp::midi::MidiEvent;
    using pulp::midi::SysexDumpView;
    using pulp::midi::UmpSysex7Reassembler;

    VirtualSource selected;
    if (!selected.create(0))
        SKIP("CoreMIDI server not reachable; skipping");
    VirtualSource other;
    REQUIRE(other.create(0));
    const auto selected_id = endpoint_id(selected.source);
    const auto other_id = endpoint_id(other.source);
    REQUIRE(selected_id != other_id);

    // A separate short-message packet follows the SysEx in the same event
    // list so negative checks can wait for consumption.
    const UInt32 marker = MIDI1UPNoteOn(0, 0, 60, 100);
    const auto start = MIDI1UPSysEx(0, kMIDISysExStatusStart, 6, 0x7d, 1, 2, 3, 4, 5);
    const auto end = MIDI1UPSysEx(0, kMIDISysExStatusEnd, 2, 6, 7, 0, 0, 0, 0);
    const auto empty = MIDI1UPSysEx(0, kMIDISysExStatusComplete, 0, 0, 0, 0, 0, 0, 0);
    const auto foreign = MIDI1UPSysEx(0, kMIDISysExStatusComplete, 1, 0x7e, 0, 0, 0, 0, 0);
    constexpr std::array<unsigned char, 10> frame{0xf0, 0x7d, 1, 2, 3, 4, 5, 6, 7, 0xf7};
    constexpr std::array<unsigned char, 2> empty_frame{0xf0, 0xf7};

    int markers = 0;
    std::atomic<int> foreign_frames{0};
    std::vector<std::uint8_t> dump;
    std::mutex mutex;
    std::condition_variable received_marker;
    const auto snapshot = [&] {
        std::lock_guard lock(mutex);
        return dump;
    };
    int expected_markers = 0;
    const auto send_selected_packets = [&](std::span<const MIDIMessage_64> messages) {
        send_sysex_packets(selected.source, messages, marker);
        std::unique_lock lock(mutex);
        ++expected_markers;
        REQUIRE(received_marker.wait_for(lock, std::chrono::seconds(2),
                                         [&] { return markers >= expected_markers; }));
    };
    const auto send_selected = [&](const MIDIMessage_64& message) {
        send_selected_packets(std::span(&message, 1));
    };
    auto midi = pulp::midi::create_midi_system();
    REQUIRE(midi);
    auto capture = midi->create_input();
    auto observe_other = midi->create_input();
    capture->set_sysex_callback([&](const std::vector<std::uint8_t>& payload, double) {
        std::lock_guard lock(mutex);
        dump.push_back(0xf0);
        dump.insert(dump.end(), payload.begin(), payload.end());
        dump.push_back(0xf7);
    });
    const auto mark = [&](const MidiEvent&) {
        std::lock_guard lock(mutex);
        ++markers;
        received_marker.notify_one();
    };
    REQUIRE(capture->open(selected_id, mark));
    observe_other->set_sysex_callback(
        [&](const std::vector<std::uint8_t>&, double) { ++foreign_frames; });
    REQUIRE(observe_other->open(other_id, [](const MidiEvent&) {}));

    send_selected(start);
    CHECK(snapshot().empty());
    send_sysex_packets(other.source, std::span(&foreign, 1));
    REQUIRE(wait_for(foreign_frames, 1));
    send_selected(end);
    REQUIRE(std::ranges::equal(snapshot(), frame));

    send_selected(empty);
    const auto expected_dump = snapshot();
    REQUIRE(expected_dump.size() == frame.size() + empty_frame.size());
    CHECK(std::ranges::equal(std::span(expected_dump).subspan(frame.size()), empty_frame));

    // Use the same path for the exact limit and the first byte over it.
    const auto send_long = [&](std::size_t payload_size) {
        send_selected(start);
        auto remaining = payload_size - 6;
        std::array<MIDIMessage_64, 8> continuations;
        continuations.fill(MIDI1UPSysEx(0, kMIDISysExStatusContinue, 6, 1, 2, 0, 0, 0, 0));
        while (remaining > 6) {
            const auto count = std::min((remaining - 1) / 6, continuations.size());
            send_selected_packets(std::span(continuations).first(count));
            remaining -= count * 6;
        }
        send_selected(
            MIDI1UPSysEx(0, kMIDISysExStatusEnd, static_cast<UInt8>(remaining), 1, 0, 0, 0, 0, 0));
    };
    constexpr auto limit = UmpSysex7Reassembler::default_maximum_payload_bytes;
    send_long(limit + 1);
    CHECK(snapshot() == expected_dump);
    send_long(limit);
    const auto with_long_frame = snapshot();
    REQUIRE(with_long_frame.size() == expected_dump.size() + limit + 2);
    CHECK(with_long_frame[expected_dump.size()] == 0xf0);
    CHECK(with_long_frame.back() == 0xf7);

    send_selected(start);
    REQUIRE(selected.destroy() == noErr);
    REQUIRE_FALSE(capture->is_open());
    capture->close();
    CHECK(snapshot() == with_long_frame);
    REQUIRE(selected.create(0));
    REQUIRE(capture->open(endpoint_id(selected.source), mark));
    send_selected(end);
    CHECK(snapshot() == with_long_frame);
    send_selected(start);
    send_selected(end);
    capture->close();

    const auto view = SysexDumpView::parse(dump);
    REQUIRE(view);
    REQUIRE(view.value().frame_count() == 4);
    REQUIRE(dump.size() == with_long_frame.size() + frame.size());
    CHECK(std::ranges::equal(std::span(dump).subspan(with_long_frame.size()), frame));
}

TEST_CASE("CoreMIDI input reports closed when its source is replaced, and reopens",
          "[midi][coremidi][reconnect]") {
    VirtualSource vs;
    if (!vs.create())
        SKIP("CoreMIDI server not reachable; skipping");

    auto system = pulp::midi::create_midi_system();
    REQUIRE(system != nullptr);
    const std::string id = std::to_string(kVirtualId);

    std::atomic<int> received{0};
    auto input = system->create_input();
    REQUIRE(input->open(id, [&](const pulp::midi::MidiEvent&) { ++received; }));
    REQUIRE(input->is_open());

    send_note(vs.source);
    REQUIRE(wait_for(received, 1));

    // The device goes away (sleep, unplug)...
    vs.destroy();
    REQUIRE_FALSE(input->is_open());

    // ...and returns under the same identifier as a new endpoint object. The
    // old handle must still report closed: it is connected to the dead object.
    REQUIRE(vs.create());
    REQUIRE_FALSE(input->is_open());

    // Reopening on the same identifier connects to the new object.
    input->close();
    REQUIRE(input->open(id, [&](const pulp::midi::MidiEvent&) { ++received; }));
    REQUIRE(input->is_open());
    send_note(vs.source);
    REQUIRE(wait_for(received, 2));
}

TEST_CASE("CoreMIDI output stops reporting open when its destination is replaced",
          "[midi][coremidi][reconnect]") {
    MIDIClientRef client = 0;
    if (MIDIClientCreate(CFSTR("PulpReconnectTestOut"), nullptr, nullptr, &client) != noErr) {
        SKIP("CoreMIDI server not reachable; skipping");
    }
    MIDIEndpointRef dest = 0;
    MIDIReadBlock sink = ^(const MIDIPacketList*, void*) {
    };
    REQUIRE(MIDIDestinationCreateWithBlock(client, CFSTR("Pulp Reconnect Dest"), &dest, sink) ==
            noErr);
    MIDIObjectSetIntegerProperty(dest, kMIDIPropertyUniqueID, kVirtualId + 1);

    auto system = pulp::midi::create_midi_system();
    auto output = system->create_output();
    REQUIRE(output->open(std::to_string(kVirtualId + 1)));
    REQUIRE(output->is_open());

    MIDIEndpointDispose(dest);
    REQUIRE_FALSE(output->is_open());
    output->close();
    MIDIClientDispose(client);
}

// ---------------------------------------------------------------------------
// close() is a barrier: once it returns, no input callback is running and none
// will run again. An owner destroys whatever the callback captured right after
// close(), so a callback still in flight is a use-after-free.
// ---------------------------------------------------------------------------

#include <unistd.h>

#include <functional>
#include <future>
#include <memory>

namespace {

constexpr SInt32 kDrainId = 0x50554C51;

struct DrainSource {
    MIDIClientRef client = 0;
    MIDIEndpointRef source = 0;
    // The virtual source is visible system-wide while it exists, so it carries
    // an obvious test name and the pid, and is disposed when the test ends.
    bool create() {
        const std::string name = "pulp-test-coremidi-" + std::to_string(getpid());
        CFStringRef cf_name =
            CFStringCreateWithCString(kCFAllocatorDefault, name.c_str(), kCFStringEncodingUTF8);
        const OSStatus client_status = MIDIClientCreate(cf_name, nullptr, nullptr, &client);
        if (client_status != noErr) {
            CFRelease(cf_name);
            return false;
        }
        const OSStatus source_status = MIDISourceCreate(client, cf_name, &source);
        CFRelease(cf_name);
        if (source_status != noErr)
            return false;
        MIDIObjectSetIntegerProperty(source, kMIDIPropertyUniqueID, kDrainId);
        return true;
    }
    ~DrainSource() {
        if (source)
            MIDIEndpointDispose(source);
        if (client)
            MIDIClientDispose(client);
    }
};

// Runs `fn` on a detached thread and reports whether it finished within the
// deadline. A close() that never returns therefore reads as a failure after
// seconds instead of hanging the process, and nothing here joins the thread.
bool finishes_within(std::chrono::milliseconds deadline, std::function<void()> fn) {
    auto done = std::make_shared<std::promise<void>>();
    auto finished = done->get_future();
    std::thread([done, fn = std::move(fn)] {
        fn();
        done->set_value();
    }).detach();
    return finished.wait_for(deadline) == std::future_status::ready;
}

// A one-shot gate a callback blocks on until the test lets it go. The hold is
// bounded, so a test that never releases it cannot wedge the CoreMIDI thread;
// the waits that follow then fail their own named checks.
struct Gate {
    std::mutex m;
    std::condition_variable cv;
    bool open = false;
    bool hold() {
        std::unique_lock lock(m);
        return cv.wait_for(lock, std::chrono::seconds(10), [&] { return open; });
    }
    void release() {
        {
            std::lock_guard lock(m);
            open = true;
        }
        cv.notify_all();
    }
};

} // namespace

TEST_CASE("CoreMIDI input close() waits for a callback that is in flight",
          "[midi][coremidi][close]") {
    DrainSource vs;
    if (!vs.create())
        SKIP("CoreMIDI server not reachable; skipping");
    auto system = pulp::midi::create_midi_system();
    REQUIRE(system != nullptr);

    Gate gate;
    std::atomic<bool> in_callback{false};
    std::atomic<bool> callback_returned{false};
    std::atomic<bool> close_returned{false};
    // What the callback touches after it is unblocked; freed right after
    // close(), exactly as an owner would. A callback that outlives close()
    // reads freed memory (a hard failure under AddressSanitizer).
    auto payload = std::make_unique<std::atomic<int>>(0);
    auto* raw = payload.get();

    auto input = system->create_input();
    REQUIRE(input->open(std::to_string(kDrainId), [&, raw](const pulp::midi::MidiEvent&) {
        in_callback = true;
        gate.hold();
        raw->fetch_add(1);
        callback_returned = true;
    }));
    send_note(vs.source);
    for (int i = 0; i < 300 && !in_callback; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(in_callback);

    std::thread closer([&] {
        input->close();
        close_returned = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    // The callback is still blocked, so close() must still be waiting.
    CHECK_FALSE(close_returned.load());

    gate.release();
    for (int i = 0; i < 500 && !close_returned; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const bool returned = close_returned.load();
    if (returned) {
        closer.join();
        CHECK(callback_returned.load());
        payload.reset();
    } else {
        // Leave the stuck thread and everything it uses alive; fail the test.
        closer.detach();
        (void)input.release();
        (void)payload.release();
        FAIL("close() did not return after the callback was released");
    }
}

TEST_CASE("CoreMIDI input delivers nothing after close() returns", "[midi][coremidi][close]") {
    DrainSource vs;
    if (!vs.create())
        SKIP("CoreMIDI server not reachable; skipping");
    auto system = pulp::midi::create_midi_system();
    REQUIRE(system != nullptr);

    std::atomic<int> received{0};
    auto input = system->create_input();
    REQUIRE(
        input->open(std::to_string(kDrainId), [&](const pulp::midi::MidiEvent&) { ++received; }));
    for (int i = 0; i < 20; ++i)
        send_note(vs.source);
    input->close();
    const int at_close = received.load();
    for (int i = 0; i < 20; ++i)
        send_note(vs.source);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(received.load() == at_close);
}

TEST_CASE("CoreMIDI input close() from inside its own callback does not deadlock",
          "[midi][coremidi][close]") {
    DrainSource vs;
    if (!vs.create())
        SKIP("CoreMIDI server not reachable; skipping");
    auto system = pulp::midi::create_midi_system();
    REQUIRE(system != nullptr);

    auto input = system->create_input();
    std::atomic<int> received{0};
    auto* raw = input.get();
    REQUIRE(input->open(std::to_string(kDrainId), [&, raw](const pulp::midi::MidiEvent&) {
        ++received;
        raw->close();
    }));

    send_note(vs.source);
    for (int i = 0; i < 300 && received.load() < 1; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    // An unlimited wait here would be a held test slot; give the nested close a
    // deadline, then close again from outside.
    CHECK(received.load() == 1);
    if (!finishes_within(std::chrono::seconds(5), [&] { input->close(); })) {
        (void)input.release();
        FAIL("close() hung after a close from inside the callback");
    }
    CHECK_FALSE(input->is_open());
}

TEST_CASE("CoreMIDI input delivers SysEx to a callback registered after open()",
          "[midi][coremidi][sysex]") {
    DrainSource vs;
    if (!vs.create())
        SKIP("CoreMIDI server not reachable; skipping");
    auto system = pulp::midi::create_midi_system();
    REQUIRE(system != nullptr);

    auto input = system->create_input();
    REQUIRE(input->open(std::to_string(kDrainId), [](const pulp::midi::MidiEvent&) {}));

    std::atomic<int> sysex_calls{0};
    // Registered after open(): this used to be dropped silently.
    input->set_sysex_callback([&](const std::vector<std::uint8_t>&, double) { ++sysex_calls; });

    MIDIEventList list;
    MIDIEventPacket* packet = MIDIEventListInit(&list, kMIDIProtocol_1_0);
    // SysEx7 complete, 2 data bytes; SysEx data is 7-bit, so the reassembler
    // drops a high-bit byte such as 0xAA.
    const UInt32 words[2] = {0x30022A3B, 0};
    MIDIEventListAdd(&list, sizeof(list), packet, 0, 2, words);
    MIDIReceivedEventList(vs.source, &list);

    for (int i = 0; i < 100 && sysex_calls.load() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(sysex_calls.load() == 1);
    input->close();
}

TEST_CASE("CoreMIDI input close() from a callback stops the rest of that event list",
          "[midi][coremidi][close]") {
    DrainSource vs;
    if (!vs.create())
        SKIP("CoreMIDI server not reachable; skipping");
    auto system = pulp::midi::create_midi_system();
    REQUIRE(system != nullptr);

    auto input = system->create_input();
    std::atomic<int> received{0};
    auto* raw = input.get();
    REQUIRE(input->open(std::to_string(kDrainId), [&, raw](const pulp::midi::MidiEvent&) {
        ++received;
        raw->close();
    }));

    // Three MIDI 1.0 channel-voice messages in one packet of one event list,
    // so all three reach the same receive-block invocation.
    MIDIEventList list;
    MIDIEventPacket* packet = MIDIEventListInit(&list, kMIDIProtocol_1_0);
    const UInt32 words[3] = {0x20903C64, 0x20903E64, 0x20904064};
    MIDIEventListAdd(&list, sizeof(list), packet, 0, 3, words);
    MIDIReceivedEventList(vs.source, &list);

    for (int i = 0; i < 300 && received.load() < 1; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    // The first delivery closed the port; the later events must not run.
    CHECK(received.load() == 1);
    input->close();
}

TEST_CASE("CoreMIDI input close() after a close from inside a callback waits for it",
          "[midi][coremidi][close]") {
    DrainSource vs;
    if (!vs.create())
        SKIP("CoreMIDI server not reachable; skipping");
    auto system = pulp::midi::create_midi_system();
    REQUIRE(system != nullptr);

    Gate gate;
    std::atomic<bool> nested_close_returned{false};
    std::atomic<bool> callback_returned{false};
    std::atomic<bool> close_returned{false};

    auto input = system->create_input();
    auto* raw = input.get();
    REQUIRE(input->open(std::to_string(kDrainId), [&, raw](const pulp::midi::MidiEvent&) {
        raw->close();
        nested_close_returned = true;
        gate.hold();
        callback_returned = true;
    }));
    send_note(vs.source);
    for (int i = 0; i < 300 && !nested_close_returned; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(nested_close_returned);

    std::thread closer([&] {
        input->close();
        close_returned = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    // The callback is still running, so this external close() must wait.
    CHECK_FALSE(close_returned.load());

    gate.release();
    for (int i = 0; i < 500 && !close_returned; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (close_returned.load()) {
        closer.join();
        CHECK(callback_returned.load());
    } else {
        closer.detach();
        (void)input.release();
        FAIL("close() did not return after the callback was released");
    }
}

TEST_CASE("CoreMIDI input: every close() after a close from inside a callback waits for it",
          "[midi][coremidi][close]") {
    DrainSource vs;
    if (!vs.create())
        SKIP("CoreMIDI server not reachable; skipping");
    auto system = pulp::midi::create_midi_system();
    REQUIRE(system != nullptr);

    Gate gate;
    std::atomic<bool> nested_close_returned{false};
    std::atomic<bool> callback_returned{false};
    std::atomic<int> closes_returned{0};

    auto input = system->create_input();
    auto* raw = input.get();
    REQUIRE(input->open(std::to_string(kDrainId), [&, raw](const pulp::midi::MidiEvent&) {
        raw->close();
        nested_close_returned = true;
        gate.hold();
        callback_returned = true;
    }));
    send_note(vs.source);
    for (int i = 0; i < 300 && !nested_close_returned; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(nested_close_returned);

    // Two external closes: the draining state must stay discoverable to both,
    // not be handed to whichever arrives first.
    std::thread first([&] {
        input->close();
        ++closes_returned;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::thread second([&] {
        input->close();
        ++closes_returned;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(closes_returned.load() == 0);

    gate.release();
    for (int i = 0; i < 500 && closes_returned.load() < 2; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (closes_returned.load() == 2) {
        first.join();
        second.join();
        CHECK(callback_returned.load());
    } else {
        first.detach();
        second.detach();
        (void)input.release();
        FAIL("close() did not return after the callback was released");
    }
}

TEST_CASE("CoreMIDI input: a callback's close() overlapping an external close() is safe",
          "[midi][coremidi][close]") {
    DrainSource vs;
    if (!vs.create())
        SKIP("CoreMIDI server not reachable; skipping");
    auto system = pulp::midi::create_midi_system();
    REQUIRE(system != nullptr);

    Gate gate;
    std::atomic<bool> in_callback{false};
    std::atomic<bool> callback_returned{false};
    std::atomic<bool> close_returned{false};

    auto input = system->create_input();
    auto* raw = input.get();
    REQUIRE(input->open(std::to_string(kDrainId), [&, raw](const pulp::midi::MidiEvent&) {
        in_callback = true;
        gate.hold();
        // Runs while the external close() below is waiting for this callback:
        // the two handoffs must be serialized (TSan reports the race otherwise)
        // and neither may deadlock.
        raw->close();
        callback_returned = true;
    }));
    send_note(vs.source);
    for (int i = 0; i < 300 && !in_callback; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(in_callback);

    std::thread closer([&] {
        input->close();
        close_returned = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK_FALSE(close_returned.load());
    gate.release();
    for (int i = 0; i < 500 && !close_returned; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (close_returned.load()) {
        closer.join();
        CHECK(callback_returned.load());
        CHECK_FALSE(input->is_open());
    } else {
        closer.detach();
        (void)input.release();
        FAIL("close() did not return after the callback was released");
    }
}
