// A screenshot-only standalone launch must never touch the audio backend.
// `--screenshot` paints a few frames, writes a PNG and exits, so the device
// callback could only ever push silence at whoever is sitting at the machine —
// and opening a device is exactly what made the Standalone format unverifiable
// without a human present. StandaloneApp::start() therefore skips the audio
// system + device entirely for such a run, while every other launch (including
// a capture that also asks for a live probe/scope/WAV readout) still creates,
// opens and starts the device exactly as before.
//
// The device lifecycle is asserted through a fake AudioSystem so both
// directions run on a machine (and in CI) with no audio hardware and, more to
// the point, without opening one.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <pulp/audio/device.hpp>
#include <pulp/format/detail/null_audio_device.hpp>
#include <pulp/format/detail/standalone_environment.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/standalone.hpp>

#ifdef __APPLE__
#include <CoreAudio/CoreAudio.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <memory>
#include <string>
#include <vector>

using namespace pulp;
using namespace pulp::format;

namespace {

// Every device-lifecycle call the host can make, counted. Shared by the fake
// system and the test so an assertion reads the tally after start().
struct DeviceCalls {
    int systems_created = 0;
    int devices_created = 0;
    int opened = 0;
    int started = 0;
    int stopped = 0;
    int closed = 0;
    bool fail_output_start = false;
};

class FakeAudioDevice : public audio::AudioDevice {
  public:
    FakeAudioDevice(DeviceCalls& calls, std::string id) : calls_(calls), id_(std::move(id)) {}

    bool open(const audio::DeviceConfig& config) override {
        ++calls_.opened;
        config_ = config;
        open_ = true;
        return true;
    }
    void close() override { ++calls_.closed; open_ = false; }
    bool start(audio::AudioCallback callback) override {
        ++calls_.started;
        if (calls_.fail_output_start && id_ == "output-device")
            return false;
        callback_ = std::move(callback);
        running_ = true;
        return true;
    }
    void stop() override { ++calls_.stopped; running_ = false; }

    void invoke(const std::vector<float>& input_samples, int frames) {
        std::vector<const float*> in_ptrs{input_samples.data()};
        std::vector<float> output(static_cast<std::size_t>(frames) * 2, 0.0f);
        std::vector<float*> out_ptrs{output.data(), output.data() + frames};
        audio::BufferView<const float> input(in_ptrs.data(), 1, static_cast<std::size_t>(frames));
        audio::BufferView<float> output_view(out_ptrs.data(), 2, static_cast<std::size_t>(frames));
        audio::CallbackContext context{config_.sample_rate, frames, 0};
        if (callback_)
            callback_(input, output_view, context);
        last_output_ = std::move(output);
    }
    const std::vector<float>& last_output() const {
        return last_output_;
    }

    bool is_open() const override { return open_; }
    bool is_running() const override { return running_; }
    audio::DeviceInfo info() const override {
        audio::DeviceInfo i;
        i.id = id_;
        i.name = "Fake Device";
        i.max_output_channels = 2;
        i.max_input_channels = 2;
        i.is_default_output = true;
        return i;
    }
    double sample_rate() const override { return config_.sample_rate; }
    int buffer_size() const override { return config_.buffer_size; }

private:
    DeviceCalls& calls_;
    std::string id_;
    audio::DeviceConfig config_{};
    audio::AudioCallback callback_;
    bool open_ = false;
    bool running_ = false;
    std::vector<float> last_output_;
};

class FakeAudioSystem : public audio::AudioSystem {
public:
    explicit FakeAudioSystem(DeviceCalls& calls) : calls_(calls) {}

    std::vector<audio::DeviceInfo> enumerate_devices() override {
        return {default_output_device()};
    }
    std::unique_ptr<audio::AudioDevice> create_device(const std::string& id) override {
        ++calls_.devices_created;
        return std::make_unique<FakeAudioDevice>(calls_, id.empty() ? "fake-device" : id);
    }
    audio::DeviceInfo default_output_device() override {
        audio::DeviceInfo i;
        i.id = "fake-device";
        i.name = "Fake Device";
        i.max_output_channels = 2;
        i.is_default_output = true;
        return i;
    }
    audio::DeviceInfo default_input_device() override { return {}; }

private:
    DeviceCalls& calls_;
};

// What the probe saw at its first callback.
struct ProbeFirstCallback {
    bool had_context = false;
    RuntimeContext context;
};
ProbeFirstCallback g_probe_first_callback;

class CaptureProbeProcessor : public Processor {
public:
    PluginDescriptor descriptor() const override {
        PluginDescriptor d;
        d.name = "StandaloneCaptureProbe";
        d.manufacturer = "PulpTest";
        d.bundle_id = "com.pulp.test.standalone-capture";
        d.input_buses = {{"Audio In", 2}};
        d.output_buses = {{"Audio Out", 2}};
        d.accepts_midi = false;  // no CoreMIDI client from a unit test
        return d;
    }
    void define_parameters(state::StateStore&) override {
        g_probe_first_callback.had_context = has_runtime_context();
        g_probe_first_callback.context = runtime_context();
    }
    void prepare(const PrepareContext&) override {}
    void process(audio::BufferView<float>& output, const audio::BufferView<const float>& input,
                 midi::MidiBuffer&, midi::MidiBuffer&, const ProcessContext& context) override {
        const auto frames = static_cast<std::size_t>(context.num_samples);
        for (std::size_t channel = 0; channel < output.num_channels(); ++channel) {
            auto* destination = output.channel_ptr(channel);
            const auto* source =
                input.num_channels() == 0
                    ? nullptr
                    : input.channel_ptr(std::min(channel, input.num_channels() - 1));
            for (std::size_t frame = 0; frame < frames; ++frame)
                destination[frame] = source ? source[frame] : 0.0f;
        }
    }
};

std::unique_ptr<Processor> make_capture_probe() {
    return std::make_unique<CaptureProbeProcessor>();
}

StandaloneConfig base_config() {
    StandaloneConfig cfg;
    cfg.sample_rate = 48000.0;
    cfg.buffer_size = 256;
    cfg.output_channels = 2;
    cfg.input_channels = 0;
    cfg.persist_settings = false;  // no ApplicationProperties I/O in a test
    return cfg;
}

// Scoped environment variable, restored on destruction so one test's env can
// never leak into the next.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* prev = std::getenv(name)) {
            had_previous_ = true;
            previous_ = prev;
        }
#if defined(_WIN32)
        _putenv_s(name, value);
#else
        ::setenv(name, value, 1);
#endif
    }
    ~ScopedEnv() {
#if defined(_WIN32)
        _putenv_s(name_.c_str(), had_previous_ ? previous_.c_str() : "");
#else
        if (had_previous_) ::setenv(name_.c_str(), previous_.c_str(), 1);
        else ::unsetenv(name_.c_str());
#endif
    }

private:
    std::string name_;
    std::string previous_;
    bool had_previous_ = false;
};

}  // namespace

namespace pulp::format {
// Injects the fake audio system so the device-lifecycle contract is asserted
// without opening real hardware. Mirrors the StandaloneRenderTestAccess hook.
struct StandaloneAudioDeviceTestAccess {
    static void set_audio_system_factory(
        StandaloneApp& app,
        std::function<std::unique_ptr<audio::AudioSystem>()> factory) {
        app.audio_system_factory_ = std::move(factory);
    }
    static audio::AudioDevice* device(StandaloneApp& app) {
        return app.audio_device_.get();
    }
    static audio::AudioDevice* input_device(StandaloneApp& app) {
        return app.audio_input_device_.get();
    }
};
}  // namespace pulp::format

using pulp::format::StandaloneAudioDeviceTestAccess;

namespace {

// Routes the app's audio system, if the host asks for one, to the fake.
// `calls.systems_created` therefore counts host requests for the backend: a
// screenshot-only run must leave it at 0.
void install_fake_audio(StandaloneApp& app, DeviceCalls& calls) {
    StandaloneAudioDeviceTestAccess::set_audio_system_factory(app, [&calls] {
        ++calls.systems_created;
        return std::make_unique<FakeAudioSystem>(calls);
    });
}

}  // namespace

TEST_CASE("Standalone screenshot capture opens no audio device",
          "[format][standalone][screenshot][audio-device]") {
    DeviceCalls calls;
    StandaloneApp app(&make_capture_probe);
    install_fake_audio(app, calls);

    StandaloneConfig cfg = base_config();
    cfg.headless = true;
    cfg.screenshot_path = "/tmp/pulp-standalone-capture-test.png";
    app.set_config(cfg);

    REQUIRE(app.start());

    // The identity assertion: the host never asked for an audio backend, so no
    // device object exists to have been created, opened or started.
    CHECK(calls.systems_created == 0);
    CHECK(calls.devices_created == 0);
    CHECK(calls.opened == 0);
    CHECK(calls.started == 0);
    CHECK(app.audio_system() == nullptr);
    CHECK(StandaloneAudioDeviceTestAccess::device(app) == nullptr);
    CHECK(app.audio_skipped_for_capture());

    // The app is otherwise live: the processor exists and was prepared, so the
    // editor the capture is about to photograph has real state behind it.
    CHECK(app.is_running());
    CHECK(app.processor() != nullptr);

    app.stop();
    CHECK_FALSE(app.is_running());
    CHECK(calls.stopped == 0);
    CHECK(calls.closed == 0);
}

TEST_CASE("Standalone without a screenshot still opens the audio device",
          "[format][standalone][audio-device]") {
    DeviceCalls calls;
    StandaloneApp app(&make_capture_probe);
    install_fake_audio(app, calls);

    StandaloneConfig cfg = base_config();
    app.set_config(cfg);

    REQUIRE(app.start());

    // The normal path is untouched: create → open → start, exactly as before.
    CHECK(calls.systems_created == 1);
    CHECK(calls.devices_created == 1);
    CHECK(calls.opened == 1);
    CHECK(calls.started == 1);
    CHECK(app.audio_system() != nullptr);
    CHECK(StandaloneAudioDeviceTestAccess::device(app) != nullptr);
    CHECK(StandaloneAudioDeviceTestAccess::device(app)->is_running());
    CHECK_FALSE(app.audio_skipped_for_capture());
    CHECK(app.is_running());

    app.stop();
    CHECK(calls.stopped == 1);
    CHECK(calls.closed == 1);
}

TEST_CASE("Standalone keeps an injected audio factory in offscreen mode",
          "[format][standalone][audio-device][null-device]") {
    ScopedEnv test_env("PULP_TEST_OFFSCREEN", "1");
    DeviceCalls calls;
    StandaloneApp app(&make_capture_probe);
    install_fake_audio(app, calls);
    app.set_config(base_config());

    REQUIRE(app.start());
    CHECK(calls.systems_created == 1);
    CHECK(calls.devices_created == 1);
    CHECK(dynamic_cast<detail::NullAudioDevice*>(StandaloneAudioDeviceTestAccess::device(app)) ==
          nullptr);

    app.stop();
}

TEST_CASE("Standalone dual-device input owns a separate lifecycle",
          "[format][standalone][audio-device][external-input]") {
    DeviceCalls calls;
    StandaloneApp app(&make_capture_probe);
    install_fake_audio(app, calls);

    auto cfg = base_config();
    cfg.audio_device_id = "output-device";
    cfg.audio_input_device_id = "input-device";
    cfg.input_channels = 1;
    app.set_config(cfg);

    REQUIRE(app.start());
    CHECK(calls.devices_created == 2);
    CHECK(calls.opened == 2);
    CHECK(calls.started == 2);

    auto* input_device =
        dynamic_cast<FakeAudioDevice*>(StandaloneAudioDeviceTestAccess::input_device(app));
    auto* output_device =
        dynamic_cast<FakeAudioDevice*>(StandaloneAudioDeviceTestAccess::device(app));
    REQUIRE(input_device != nullptr);
    REQUIRE(output_device != nullptr);
    std::vector<float> source(4096, 0.25f);
    input_device->invoke(source, 4096);
    output_device->invoke({}, 4096);
    REQUIRE(output_device->last_output().size() == 8192);
    CHECK(output_device->last_output()[0] == Catch::Approx(0.25f));
    CHECK(output_device->last_output()[4096] == Catch::Approx(0.25f));
    output_device->invoke({}, 4097);
    REQUIRE(output_device->last_output().size() == 8194);
    CHECK(output_device->last_output()[0] == 0.0f);
    CHECK(output_device->last_output()[4096] == 0.0f);

    app.stop();
    CHECK(calls.stopped == 2);
    CHECK(calls.closed == 2);
}

TEST_CASE("Standalone dual-device start failure tears down input",
          "[format][standalone][audio-device][external-input]") {
    DeviceCalls calls;
    calls.fail_output_start = true;
    StandaloneApp app(&make_capture_probe);
    install_fake_audio(app, calls);
    auto cfg = base_config();
    cfg.audio_device_id = "output-device";
    cfg.audio_input_device_id = "input-device";
    cfg.input_channels = 1;
    app.set_config(cfg);

    CHECK_FALSE(app.start());
    CHECK(calls.started == 2);
    CHECK(calls.stopped == 1);
    CHECK(calls.closed == 2);
}

TEST_CASE("Standalone capture keeps audio when a live readout is requested",
          "[format][standalone][screenshot][audio-device]") {
    StandaloneConfig cfg = base_config();
    cfg.headless = true;
    cfg.screenshot_path = "/tmp/pulp-standalone-capture-test.png";

    SECTION("probe JSON") {
        cfg.audio_probe_json_path = "/tmp/pulp-probe.json";
    }
    SECTION("scope JSON") {
        cfg.audio_scope_json_path = "/tmp/pulp-scope.json";
    }
    SECTION("capture WAV") {
        cfg.audio_capture_wav_path = "/tmp/pulp-capture.wav";
    }
    SECTION("rolling capture WAV") {
        cfg.audio_capture_rolling_path = "/tmp/pulp-rolling.wav";
    }
    SECTION("explicit keep-audio opt-in") {
        cfg.screenshot_keeps_audio = true;
    }

    DeviceCalls calls;
    StandaloneApp app(&make_capture_probe);
    install_fake_audio(app, calls);
    app.set_config(cfg);

    REQUIRE(app.start());

    // These readouts are produced BY the render callback, so the device has to
    // run for the capture to mean anything.
    CHECK(calls.devices_created == 1);
    CHECK(calls.opened == 1);
    CHECK(calls.started == 1);
    CHECK_FALSE(app.audio_skipped_for_capture());

    app.stop();
}

TEST_CASE("standalone_capture_skips_audio decides on the whole request",
          "[format][standalone][screenshot][audio-device]") {
    using detail::standalone_capture_skips_audio;

    StandaloneConfig cfg = base_config();

    // No capture requested: an ordinary launch always gets its device.
    CHECK_FALSE(standalone_capture_skips_audio(cfg));

    cfg.screenshot_path = "/tmp/shot.png";
    CHECK(standalone_capture_skips_audio(cfg));

    SECTION("a probe JSON readout keeps audio") {
        cfg.audio_probe_json_path = "/tmp/probe.json";
        CHECK_FALSE(standalone_capture_skips_audio(cfg));
    }
    SECTION("a scope JSON readout keeps audio") {
        cfg.audio_scope_json_path = "/tmp/scope.json";
        CHECK_FALSE(standalone_capture_skips_audio(cfg));
    }
    SECTION("a capture WAV readout keeps audio") {
        cfg.audio_capture_wav_path = "/tmp/capture.wav";
        CHECK_FALSE(standalone_capture_skips_audio(cfg));
    }
    SECTION("a rolling capture WAV readout keeps audio") {
        cfg.audio_capture_rolling_path = "/tmp/rolling.wav";
        CHECK_FALSE(standalone_capture_skips_audio(cfg));
    }
    SECTION("the explicit opt-in keeps audio") {
        cfg.screenshot_keeps_audio = true;
        CHECK_FALSE(standalone_capture_skips_audio(cfg));
    }
    SECTION("headless alone does not skip audio") {
        cfg.screenshot_path.clear();
        cfg.headless = true;
        CHECK_FALSE(standalone_capture_skips_audio(cfg));
    }
}

TEST_CASE("PULP_SCREENSHOT_KEEP_AUDIO opts a capture back into audio",
          "[format][standalone][screenshot][audio-device]") {
    StandaloneConfig cfg = base_config();
    cfg.screenshot_path = "/tmp/shot.png";

    {
        ScopedEnv keep("PULP_SCREENSHOT_KEEP_AUDIO", "1");
        auto resolved = detail::standalone_config_from_environment(cfg);
        CHECK(resolved.screenshot_keeps_audio);
        CHECK_FALSE(detail::standalone_capture_skips_audio(resolved));
    }

    {
        ScopedEnv keep("PULP_SCREENSHOT_KEEP_AUDIO", "0");
        auto resolved = detail::standalone_config_from_environment(cfg);
        CHECK_FALSE(resolved.screenshot_keeps_audio);
        CHECK(detail::standalone_capture_skips_audio(resolved));
    }
}

// ── PULP_AUDIO_DEVICE=null ──────────────────────────────────────────────────
//
// A measurement session must run the whole audio graph at real-time rate
// without reaching the user's speakers.

namespace {

// Counts process() calls and records the peak input sample it saw, so a test
// can tell the test signal reached the processor.
class CountingProcessor : public Processor {
public:
    static inline std::atomic<int> blocks{0};
    static inline std::atomic<float> peak_input{0.0f};
    // steady_clock ticks of the first and latest process() call.
    static inline std::atomic<std::int64_t> first_tick{0};
    static inline std::atomic<std::int64_t> last_tick{0};

    PluginDescriptor descriptor() const override {
        PluginDescriptor d;
        d.name = "StandaloneNullDeviceProbe";
        d.manufacturer = "PulpTest";
        d.bundle_id = "com.pulp.test.standalone-null-device";
        d.input_buses = {{"Audio In", 2}};
        d.output_buses = {{"Audio Out", 2}};
        d.accepts_midi = false;
        return d;
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const PrepareContext&) override {}
    void process(audio::BufferView<float>&,
                 const audio::BufferView<const float>& input,
                 midi::MidiBuffer&, midi::MidiBuffer&,
                 const ProcessContext&) override {
        float peak = 0.0f;
        for (std::size_t c = 0; c < input.num_channels(); ++c)
            for (std::size_t i = 0; i < input.num_samples(); ++i)
                peak = std::max(peak, std::abs(input.channel(c)[i]));
        if (peak > peak_input.load()) peak_input.store(peak);
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        std::int64_t unset = 0;
        first_tick.compare_exchange_strong(unset, now);
        last_tick.store(now);
        blocks.fetch_add(1);
    }
};

std::unique_ptr<Processor> make_counting_probe() {
    return std::make_unique<CountingProcessor>();
}

#ifdef __APPLE__
// Whether this process is running IO on any CoreAudio device. A process the
// HAL has no process object for has never started IO.
bool process_running_coreaudio_io() {
    if (__builtin_available(macOS 14.0, *)) {
        AudioObjectPropertyAddress translate{kAudioHardwarePropertyTranslatePIDToProcessObject,
                                             kAudioObjectPropertyScopeGlobal,
                                             kAudioObjectPropertyElementMain};
        pid_t pid = getpid();
        AudioObjectID process = kAudioObjectUnknown;
        UInt32 size = sizeof(process);
        REQUIRE(AudioObjectGetPropertyData(kAudioObjectSystemObject, &translate,
                                           sizeof(pid), &pid, &size, &process) == noErr);
        if (process == kAudioObjectUnknown) return false;
        AudioObjectPropertyAddress running_address{kAudioProcessPropertyIsRunning,
                                                   kAudioObjectPropertyScopeGlobal,
                                                   kAudioObjectPropertyElementMain};
        UInt32 running = 0;
        size = sizeof(running);
        REQUIRE(AudioObjectGetPropertyData(process, &running_address, 0, nullptr,
                                           &size, &running) == noErr);
        return running != 0;
    }
    return false;
}
#endif

}  // namespace

TEST_CASE("PULP_AUDIO_DEVICE selects the null device only for 'null'",
          "[format][standalone][audio-device][null-device]") {
    CHECK(detail::null_audio_device_requested("null"));
    CHECK(detail::null_audio_device_requested("NULL"));
    CHECK_FALSE(detail::null_audio_device_requested(nullptr));
    CHECK_FALSE(detail::null_audio_device_requested(""));
    CHECK_FALSE(detail::null_audio_device_requested("nul"));
    CHECK_FALSE(detail::null_audio_device_requested("default"));
}

TEST_CASE("a test run selects the null device unless a device is named or configured",
          "[format][standalone][audio-device][null-device]") {
    // No device named anywhere: the test switch decides.
    CHECK(detail::null_audio_device_selected(nullptr, "", "1"));
    CHECK(detail::null_audio_device_selected("", "", "1"));
    CHECK_FALSE(detail::null_audio_device_selected(nullptr, "", nullptr));
    CHECK_FALSE(detail::null_audio_device_selected(nullptr, "", ""));
    CHECK_FALSE(detail::null_audio_device_selected(nullptr, "", "0"));
    CHECK_FALSE(detail::null_audio_device_selected(nullptr, "", "off"));
    // PULP_AUDIO_DEVICE wins in both directions.
    CHECK(detail::null_audio_device_selected("null", "", nullptr));
    CHECK(detail::null_audio_device_selected("null", "BuiltInSpeakerDevice", "1"));
    CHECK_FALSE(detail::null_audio_device_selected("default", "", "1"));
    // A device pinned in StandaloneConfig opens even in a test run.
    CHECK_FALSE(detail::null_audio_device_selected(nullptr, "BuiltInSpeakerDevice", "1"));
    CHECK_FALSE(detail::null_audio_device_selected("", "BuiltInSpeakerDevice", "1"));
}

TEST_CASE("a standalone under PULP_TEST_OFFSCREEN opens the null device",
          "[format][standalone][audio-device][null-device]") {
    ScopedEnv test_env("PULP_TEST_OFFSCREEN", "1");
    ScopedEnv device_env("PULP_AUDIO_DEVICE", ""); // no device named

    StandaloneApp app(&make_counting_probe);
    StandaloneConfig cfg = base_config();
    cfg.input_channels = 2; // an effect: the platform path would open an input
    cfg.headless = true;
    app.set_config(cfg);
    const bool started = app.start();
    auto* device = StandaloneAudioDeviceTestAccess::device(app);
    const bool is_null = dynamic_cast<detail::NullAudioDevice*>(device) != nullptr;
    app.stop();

    REQUIRE(started);
    // The platform device would mean a CoreAudio HAL query, and with it a
    // Microphone permission check against the test process.
    CHECK(is_null);
}

TEST_CASE("PULP_AUDIO_DEVICE=null overrides an injected audio factory",
          "[format][standalone][audio-device][null-device]") {
    ScopedEnv device_env("PULP_AUDIO_DEVICE", "null");

    DeviceCalls calls;
    StandaloneApp app(&make_capture_probe);
    install_fake_audio(app, calls);
    app.set_config(base_config());

    REQUIRE(app.start());
    auto* device = StandaloneAudioDeviceTestAccess::device(app);
    REQUIRE(device != nullptr);
    CHECK(dynamic_cast<detail::NullAudioDevice*>(device) != nullptr);
    CHECK(calls.systems_created == 0);
    CHECK(calls.devices_created == 0);

    app.stop();
}

TEST_CASE("NullAudioDevice delivers blocks at the real-time rate",
          "[audio][null-device]") {
    detail::NullAudioDevice device;
    audio::DeviceConfig config;
    config.sample_rate = 48000.0;
    config.buffer_size = 256;
    config.input_channels = 2;
    config.output_channels = 2;
    REQUIRE(device.open(config));

    std::atomic<bool> contiguous{true};
    std::atomic<bool> silent_input{true};
    std::atomic<std::uint64_t> expected_next{0};
    std::atomic<std::int64_t> first_tick{0};
    std::atomic<std::int64_t> last_tick{0};
    REQUIRE(device.start([&](const audio::BufferView<const float>& in,
                             audio::BufferView<float>& out,
                             const audio::CallbackContext& ctx) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        std::int64_t unset = 0;
        first_tick.compare_exchange_strong(unset, now);
        last_tick.store(now);
        if (ctx.sample_position != expected_next.load()) contiguous = false;
        expected_next = ctx.sample_position + static_cast<std::uint64_t>(ctx.buffer_size);
        if (in.num_channels() != 2 || out.num_channels() != 2 ||
            in.num_samples() != 256)
            contiguous = false;
        for (std::size_t c = 0; c < in.num_channels(); ++c)
            for (std::size_t i = 0; i < in.num_samples(); ++i)
                if (in.channel(c)[i] != 0.0f) silent_input = false;
    }));

    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    device.stop();
    const auto blocks = device.blocks_rendered();
    const auto dropped = device.periods_dropped();

    // Paced by the callbacks' own clock, not by when this thread sampled the
    // counter: on a loaded host or under background QoS the render thread
    // wakes late and then delivers the owed periods back to back, so a
    // snapshot taken between wakes undercounts a device that keeps time.
    const double covered = std::chrono::duration<double>(
        std::chrono::steady_clock::duration(last_tick.load() - first_tick.load())).count();
    const double expected = covered * 48000.0 / 256.0 + 1.0;
    // A device that stops mid catch-up may still owe up to its lateness bound.
    const double owed = std::chrono::duration<double>(
        detail::null_device_max_late(48000.0, 256)).count() * 48000.0 / 256.0;
    INFO("blocks " << blocks << " + dropped " << dropped << ", expected ~" << expected
                   << " over " << covered << " s of callbacks, up to " << owed << " owed");
    REQUIRE(covered > 0.2);
    // Every period was delivered, counted as dropped, or still within the
    // catch-up bound: never stalled silently, never free-running.
    CHECK(static_cast<double>(blocks + dropped) + owed + 2.0 >= expected);
    CHECK(blocks <= static_cast<std::uint64_t>(expected * 1.1) + 2);
    CHECK(contiguous.load());
    CHECK(silent_input.load());
    CHECK_FALSE(device.is_running());
}

TEST_CASE("NullAudioDevice catches up a late wake instead of dropping it",
          "[audio][null-device]") {
    // A timer coalesced under background QoS can fire tens of milliseconds
    // late; a few periods of tolerance dropped most blocks there.
    const auto period = std::chrono::duration<double>(256.0 / 48000.0);
    const auto max_late = detail::null_device_max_late(48000.0, 256);
    CHECK(max_late >= std::chrono::milliseconds(250));
    CHECK(max_late >= std::chrono::duration_cast<std::chrono::nanoseconds>(period * 4));
    // A very long period still tolerates at least four of them.
    CHECK(detail::null_device_max_late(8000.0, 4096) >=
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::duration<double>(4 * 4096.0 / 8000.0)));
}

TEST_CASE("Standalone with PULP_AUDIO_DEVICE=null bypasses the product factory and saved device",
          "[format][standalone][audio-device][null-device]") {
    ScopedEnv device_env("PULP_AUDIO_DEVICE", "null");
    ScopedEnv signal_env("PULP_TEST_SIGNAL", "sine");
    CountingProcessor::blocks = 0;
    CountingProcessor::peak_input = 0.0f;
    CountingProcessor::first_tick = 0;
    CountingProcessor::last_tick = 0;

    DeviceCalls calls;
    StandaloneApp app(&make_counting_probe);
    install_fake_audio(app, calls);
    StandaloneConfig cfg = base_config();
    cfg.input_channels = 2;
    cfg.headless = true;
    cfg.audio_device_id = "output-device";
    app.set_config(cfg);
    REQUIRE(app.start());
    CHECK(calls.systems_created == 0);

    auto* device = StandaloneAudioDeviceTestAccess::device(app);
    REQUIRE(device != nullptr);
    CHECK(dynamic_cast<detail::NullAudioDevice*>(device) != nullptr);
    CHECK(device->info().id == detail::kNullAudioDeviceId);

    auto* null_device = dynamic_cast<detail::NullAudioDevice*>(device);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
#ifdef __APPLE__
    // The engine is rendering, and this process runs no CoreAudio IO.
    CHECK_FALSE(process_running_coreaudio_io());
#endif
    const auto dropped = null_device ? null_device->periods_dropped() : 0;
    app.stop();
    const int blocks = CountingProcessor::blocks.load();

    // Timed by the processor's own calls, as in the device test above: a late
    // wake delivers the owed blocks back to back, after any fixed sample point.
    const double covered = std::chrono::duration<double>(std::chrono::steady_clock::duration(
        CountingProcessor::last_tick.load() - CountingProcessor::first_tick.load())).count();
    const double expected = covered * cfg.sample_rate / cfg.buffer_size + 1.0;
    const double owed = std::chrono::duration<double>(
        detail::null_device_max_late(cfg.sample_rate, cfg.buffer_size)).count() *
        cfg.sample_rate / cfg.buffer_size;
    INFO("processed " << blocks << " blocks + " << dropped << " dropped, expected ~"
                      << expected << " over " << covered << " s, up to " << owed << " owed");
    REQUIRE(covered > 0.15);
    CHECK(static_cast<double>(blocks) + static_cast<double>(dropped) + owed + 4.0 >= expected);
    CHECK(blocks <= static_cast<int>(expected * 1.15) + 4);
    // The test signal still feeds the input.
    CHECK(CountingProcessor::peak_input.load() > 0.01f);
}

TEST_CASE("StandaloneApp publishes a standalone-app context before the first callback",
          "[format][standalone][runtime-context]") {
    g_probe_first_callback = {};
    DeviceCalls calls;
    StandaloneApp app(&make_capture_probe);
    install_fake_audio(app, calls);

    StandaloneConfig cfg = base_config();
    cfg.headless = true;
    cfg.screenshot_path = "/tmp/pulp-standalone-runtime-context-test.png";
    app.set_config(cfg);
    REQUIRE(app.start());

    REQUIRE(g_probe_first_callback.had_context);
    CHECK(g_probe_first_callback.context.format == WrapperFormat::standalone);
    CHECK(g_probe_first_callback.context.embedding == Embedding::standalone_app);
    // Derived from the embedding, not from this test binary's process name.
    CHECK(g_probe_first_callback.context.host.type == HostType::Standalone);
    REQUIRE(app.processor() != nullptr);
    CHECK(app.processor()->editor_host_kind() == EditorHostKind::standalone);

    app.stop();
}
