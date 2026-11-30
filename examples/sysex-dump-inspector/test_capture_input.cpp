#include <pulp/midi/device.hpp>
#include <pulp/midi/sysex_dump.hpp>

#include <chrono>
#include <cstdlib>
#include <semaphore>
#include <thread>
#include <utility>

namespace pulp::midi {
namespace {

std::vector<std::uint8_t> delivery(std::vector<std::uint8_t> payload) {
#if defined(PULP_SYSEX_FIXTURE_FRAMED)
    payload.insert(payload.begin(), 0xF0);
    payload.push_back(0xF7);
#endif
    return payload;
}

class FixtureInput final : public MidiInput {
  public:
    explicit FixtureInput(MidiSysexCallback& late_callback) : late_callback_(late_callback) {}

    ~FixtureInput() override {
        if (callback_)
            std::abort();
    }

    void set_sysex_callback(MidiSysexCallback callback) override {
        callback_ = std::move(callback);
    }

    bool open(const std::string& id, MidiInputCallback) override {
        if (id == "open-failure")
            return false;
        open_ = id != "disconnected";
        if (id == "selected") {
            worker_ = std::thread([this] {
                after_open_.acquire();
                callback_(delivery({0x7D, 0x00, 0x7F}), 0);
                callback_(delivery({0x7E, 0x23}), 0);
            });
            return true;
        }
        if (id == "slow-open")
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (id == "empty" || id == "slow-open") {
            callback_(delivery({}), 0);
        } else if (id == "maximum" || id == "overflow") {
            const auto bytes = SysexDumpLimits{}.max_frame_bytes - 2 + (id == "overflow");
            callback_(delivery(std::vector<std::uint8_t>(bytes, 0x01)), 0);
        } else if (id == "malformed") {
            callback_(delivery({0x41, 0x90}), 0);
        } else if (id == "two-frames") {
            callback_({0xF0, 0x41, 0xF7, 0xF0, 0x42, 0xF7}, 0);
        } else if (id == "partial") {
            callback_({0xF0, 0x41}, 0);
        } else {
            return true;
        }
        callback_(delivery({0x7E, 0x23}), 0);
        return true;
    }

    void close() override {
        open_ = false;
        if (worker_.joinable()) {
            allow_delivery();
            worker_.join();
        }
        late_callback_ = std::exchange(callback_, {});
        late_callback_(delivery({0x42}), 0);
    }

    bool is_open() const override {
        allow_delivery();
        return open_;
    }

  private:
    void allow_delivery() const {
        if (!observed_open_) {
            observed_open_ = true;
            after_open_.release();
        }
    }

    MidiSysexCallback& late_callback_;
    MidiSysexCallback callback_;
    std::thread worker_;
    mutable std::binary_semaphore after_open_{0};
    mutable bool observed_open_ = false;
    bool open_ = false;
};

class FixtureSystem final : public MidiSystem {
  public:
    ~FixtureSystem() override {
        if (late_callback_)
            late_callback_(delivery({0x43}), 0);
    }

    std::vector<MidiPortInfo> enumerate_inputs() override {
        std::vector<MidiPortInfo> ports;
        for (const auto* id : {"selected", "empty", "slow-open", "maximum", "overflow", "malformed",
                               "two-frames", "partial", "disconnected", "silent", "open-failure",
                               "offline", "0", "duplicate", "duplicate", "stale", "stale"}) {
            MidiPortInfo port;
            port.id = id;
            port.online = port.id != "offline" && port.id != "stale";
            ports.push_back(std::move(port));
        }
        return ports;
    }

    std::vector<MidiPortInfo> enumerate_outputs() override {
        return {};
    }
    std::unique_ptr<MidiInput> create_input() override {
        return std::make_unique<FixtureInput>(late_callback_);
    }
    std::unique_ptr<MidiOutput> create_output() override {
        return {};
    }

  private:
    MidiSysexCallback late_callback_;
};

} // namespace

std::unique_ptr<MidiSystem> create_midi_system() {
    return std::make_unique<FixtureSystem>();
}

} // namespace pulp::midi
