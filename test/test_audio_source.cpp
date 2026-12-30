#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <pulp/audio/source.hpp>
#include <pulp/audio/source_player.hpp>
#include <pulp/audio/transport_source.hpp>
#include <pulp/audio/format_reader_source.hpp>
#include <pulp/audio/mmap_reader.hpp>
#include <pulp/audio/audio_file.hpp>

#include "harness/rt_allocation_probe.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace pulp::audio;
using Catch::Matchers::WithinAbs;

namespace {

std::filesystem::path fr_tmp_wav() {
    static std::atomic<int> counter{0};
    return std::filesystem::temp_directory_path() /
           ("pulp_fmt_reader_src_" + std::to_string(counter.fetch_add(1)) + ".wav");
}

// Deterministic, channel-distinct, 16-bit-PCM-friendly generator.
float fr_sample(std::uint64_t frame, std::uint32_t ch) {
    return (static_cast<float>(frame % 97) / 97.0f) * 0.5f - 0.25f
         + static_cast<float>(ch) * 0.1f;
}

bool fr_near(float a, float b) { return std::fabs(a - b) < 3e-4f; }

}  // namespace

TEST_CASE("AudioFormatReaderSource decodes blocks, offsets, EOF, loop, channel fill",
          "[audio][source][format-reader]") {
    constexpr std::uint32_t channels = 2;
    constexpr std::uint64_t total = 200;

    const auto path = fr_tmp_wav();
    std::filesystem::remove(path);

    AudioFileData data;
    data.sample_rate = 48000;
    data.channels.resize(channels);
    for (std::uint32_t ch = 0; ch < channels; ++ch) {
        data.channels[ch].resize(total);
        for (std::uint64_t f = 0; f < total; ++f)
            data.channels[ch][f] = fr_sample(f, ch);
    }
    REQUIRE(write_wav_file(path.string(), data));

    auto reader = std::make_shared<MemoryMappedAudioReader>();
    REQUIRE(reader->open(path.string()));

    AudioFormatReaderSource src(reader);
    REQUIRE(src.prepare_file());
    src.prepare_to_play(64, 48000.0);
    REQUIRE(src.get_total_length() == total);  // guards the num_frames field fix
    REQUIRE(src.get_next_read_position() == 0);

    // A block carrying `nch` channels over a `start+count`-long backing; the
    // source writes [start, start+count). Returns the backing buffers.
    auto run_block = [&](std::uint32_t nch, int start, int count)
        -> std::vector<std::vector<float>> {
        std::vector<std::vector<float>> back(
            nch, std::vector<float>(static_cast<std::size_t>(start + count), -9.0f));
        std::vector<float*> ptrs(nch);
        for (std::uint32_t c = 0; c < nch; ++c) ptrs[c] = back[c].data();
        BufferView<float> view(ptrs.data(), nch,
                               static_cast<std::size_t>(start + count));
        src.get_next_audio_block(view, start, count);
        return back;
    };

    // Consecutive blocks reconstruct the file in order and advance position.
    auto b0 = run_block(channels, 0, 64);
    for (std::uint32_t ch = 0; ch < channels; ++ch)
        for (int i = 0; i < 64; ++i)
            REQUIRE(fr_near(b0[ch][i], fr_sample(static_cast<std::uint64_t>(i), ch)));
    REQUIRE(src.get_next_read_position() == 64);

    // start_sample offset: only [8,24) is written; the rest stays sentinel.
    src.set_next_read_position(0);
    auto off = run_block(channels, 8, 16);
    for (std::uint32_t ch = 0; ch < channels; ++ch) {
        for (int i = 0; i < 8; ++i) REQUIRE(off[ch][i] == -9.0f);
        for (int i = 8; i < 24; ++i)
            REQUIRE(fr_near(off[ch][i], fr_sample(static_cast<std::uint64_t>(i - 8), ch)));
    }

    // EOF zero-fill: 10 real frames then 30 silent, non-looping.
    src.set_looping(false);
    src.set_next_read_position(total - 10);
    auto tail = run_block(channels, 0, 40);
    for (std::uint32_t ch = 0; ch < channels; ++ch) {
        for (int i = 0; i < 10; ++i)
            REQUIRE(fr_near(tail[ch][i], fr_sample(total - 10 + i, ch)));
        for (int i = 10; i < 40; ++i) REQUIRE(tail[ch][i] == 0.0f);
    }
    REQUIRE(src.get_next_read_position() == total);

    // A callback after a partial EOF tail stays silent instead of repeating
    // the tail, and the non-looping read head remains at EOF.
    auto after_tail = run_block(channels, 0, 8);
    for (const auto& channel : after_tail)
        for (float sample : channel)
            REQUIRE(sample == 0.0f);
    REQUIRE(src.get_next_read_position() == total);

    // Looping wraps the read head to 0 mid-block.
    src.set_looping(true);
    src.set_next_read_position(total - 4);
    auto loop = run_block(channels, 0, 8);
    for (std::uint32_t ch = 0; ch < channels; ++ch) {
        for (int i = 0; i < 4; ++i)
            REQUIRE(fr_near(loop[ch][i], fr_sample(total - 4 + i, ch)));
        for (int i = 4; i < 8; ++i)
            REQUIRE(fr_near(loop[ch][i], fr_sample(static_cast<std::uint64_t>(i - 4), ch)));
    }
    REQUIRE(src.get_next_read_position() == 4);

    // Wider output preserves the file channels and silences the missing ones.
    src.set_looping(false);
    src.set_next_read_position(0);
    auto wide = run_block(3, 0, 32);
    for (std::uint32_t ch = 0; ch < channels; ++ch)
        for (int i = 0; i < 32; ++i)
            REQUIRE(fr_near(wide[ch][i], fr_sample(static_cast<std::uint64_t>(i), ch)));

    for (float sample : wide[2])
        REQUIRE(sample == 0.0f);

    // Detached source (no reader) zero-fills without a prepared snapshot.
    AudioFormatReaderSource detached;
    detached.prepare_to_play(32, 48000.0);
    REQUIRE(detached.get_total_length() == 0);
    std::vector<float> l(16, 0.7f), r(16, 0.7f);
    float* dptrs[2] = {l.data(), r.data()};
    BufferView<float> dview(dptrs, 2, 16);
    detached.get_next_audio_block(dview, 0, 16);
    for (int i = 0; i < 16; ++i) { REQUIRE(l[i] == 0.0f); REQUIRE(r[i] == 0.0f); }

    reader->close();
    std::filesystem::remove(path);
}

TEST_CASE("AudioFormatReaderSource callback uses prepared data without reader access",
          "[audio][source][format-reader][rt]") {
    const auto path = fr_tmp_wav();
    std::filesystem::remove(path);
    AudioFileData data;
    data.sample_rate = 48000;
    data.channels = {{0.1f, 0.2f, 0.3f, 0.4f}};
    REQUIRE(write_wav_file(path.string(), data));

    auto reader = std::make_shared<MemoryMappedAudioReader>();
    REQUIRE(reader->open(path.string()));
    AudioFormatReaderSource source(reader);
    REQUIRE(source.prepare_file());
    source.prepare_to_play(4, 48000.0);
    reader->close();

    Buffer<float> output(1, 4);
    source.get_next_audio_block(output.view(), 0, 4);
    REQUIRE_THAT(output.channel(0)[0], WithinAbs(0.1f, 3e-4f));
    REQUIRE_THAT(output.channel(0)[3], WithinAbs(0.4f, 3e-4f));

    source.set_looping(true);
    source.set_next_read_position(3);
    source.get_next_audio_block(output.view(), 0, 4);
    REQUIRE(source.get_total_length() == 4);
    REQUIRE_THAT(output.channel(0)[0], WithinAbs(0.4f, 3e-4f));
    REQUIRE_THAT(output.channel(0)[1], WithinAbs(0.1f, 3e-4f));
    REQUIRE_THAT(output.channel(0)[2], WithinAbs(0.2f, 3e-4f));
    REQUIRE_THAT(output.channel(0)[3], WithinAbs(0.3f, 3e-4f));
    REQUIRE(source.get_next_read_position() == 3);

    std::filesystem::remove(path);
}

TEST_CASE("AudioSourcePlayer keeps a prepared file across callback re-preparation",
          "[audio][source-player][format-reader][rt-safety]") {
    const auto path = fr_tmp_wav();
    AudioFileData data;
    data.sample_rate = 48000;
    data.channels = {{0.1f, 0.2f, 0.3f, 0.4f}};
    REQUIRE(write_wav_file(path.string(), data));

    auto reader = std::make_shared<MemoryMappedAudioReader>();
    REQUIRE(reader->open(path.string()));
    AudioFormatReaderSource source(reader);
    REQUIRE(source.prepare_file());
    reader->close();

    AudioSourcePlayer player;
    player.set_source(&source);
    Buffer<float> output(1, 4);
    {
        pulp::test::RtAllocationProbe probe;
        player.audio_callback(output.view(), 4, 48000.0);
        REQUIRE(probe.allocation_count() == 0);
    }
    REQUIRE_THAT(output.channel(0)[0], WithinAbs(0.1f, 3e-4f));
    REQUIRE_THAT(output.channel(0)[3], WithinAbs(0.4f, 3e-4f));

    source.set_next_read_position(0);
    {
        pulp::test::RtAllocationProbe probe;
        player.audio_callback(output.view(), 4, 96000.0);
        REQUIRE(probe.allocation_count() == 0);
    }
    REQUIRE_THAT(output.channel(0)[0], WithinAbs(0.1f, 3e-4f));
    REQUIRE_THAT(output.channel(0)[3], WithinAbs(0.4f, 3e-4f));

    std::filesystem::remove(path);
}

TEST_CASE("AudioFormatReaderSource publishes snapshots across concurrent callbacks",
          "[audio][source][format-reader][concurrency]") {
    const auto path = fr_tmp_wav();
    AudioFileData data;
    data.sample_rate = 48000;
    data.channels = {{0.25f, 0.5f, 0.75f, 1.0f}};
    REQUIRE(write_wav_file(path.string(), data));

    auto reader = std::make_shared<MemoryMappedAudioReader>();
    REQUIRE(reader->open(path.string()));
    AudioFormatReaderSource source(reader);
    REQUIRE(source.prepare_file());

    std::atomic<bool> running{true};
    std::atomic<bool> invalid_sample{false};
    std::thread callback([&] {
        Buffer<float> output(1, 4);
        while (running.load(std::memory_order_relaxed)) {
            const auto length = source.get_total_length();
            if (length != 0 && length != 4)
                invalid_sample.store(true, std::memory_order_relaxed);
            source.get_next_audio_block(output.view(), 0, 4);
            for (float sample : output.channel(0)) {
                if (!fr_near(sample, 0.25f) && !fr_near(sample, 0.5f) && !fr_near(sample, 0.75f) &&
                    !fr_near(sample, 1.0f) && sample != 0.0f)
                    invalid_sample.store(true, std::memory_order_relaxed);
            }
            source.set_next_read_position(0);
        }
    });

    for (int i = 0; i < 200; ++i) {
        source.set_reader(reader);
        REQUIRE(source.prepare_file());
    }
    running.store(false, std::memory_order_relaxed);
    callback.join();
    REQUIRE_FALSE(invalid_sample.load(std::memory_order_relaxed));

    std::filesystem::remove(path);
}

// ────────────────────────────────────────────────────────────────────────
// macOS plan item 1.8 — AudioSource hierarchy
//
// Verifies the abstract bases + AudioTransportSource transport
// control + AudioSourcePlayer host-callback bridge.
// AudioFormatReaderSource has its own real-file coverage path via
// the existing MemoryMappedAudioReader tests; here we use a fake
// constant-tone PositionableAudioSource that doesn't need a real
// audio file.
// ────────────────────────────────────────────────────────────────────────

namespace {

/// Toy PositionableAudioSource — produces a constant `value` sample
/// for `total_length` frames. Records prepare/release lifecycle for
/// the tests.
class ConstantSource : public PositionableAudioSource {
public:
    ConstantSource(float value, uint64_t total_length, std::size_t channels)
        : value_(value), total_length_(total_length), channels_(channels) {}

    void prepare_to_play(int samples_per_block, double sample_rate) override {
        last_block_size = samples_per_block;
        last_sample_rate = sample_rate;
        ++prepare_calls;
    }
    void release_resources() override { ++release_calls; }

    void get_next_audio_block(BufferView<float> out,
                                int start_sample,
                                int num_samples) override {
        ++block_calls;
        for (std::size_t ch = 0; ch < std::min(out.num_channels(), channels_); ++ch) {
            float* ptr = out.channel_ptr(ch) + start_sample;
            for (int i = 0; i < num_samples; ++i) {
                if (read_pos_ >= total_length_) {
                    if (looping_) read_pos_ = 0;
                    else { ptr[i] = 0.0f; continue; }
                }
                ptr[i] = value_;
                ++read_pos_; // advance per-sample (per-channel is fine here
                             // because all channels read the same constant)
            }
        }
        // Walk back the per-sample advance for the extra channels —
        // we only want read_pos_ to advance by num_samples once.
        // Simpler: rewind, then advance once.
        read_pos_ -= static_cast<uint64_t>(num_samples)
                     * std::min(out.num_channels(), channels_);
        // Advance exactly num_samples worth.
        const auto safe_advance = std::min<uint64_t>(
            static_cast<uint64_t>(num_samples), total_length_ - read_pos_);
        read_pos_ += safe_advance;
        if (looping_ && read_pos_ >= total_length_) read_pos_ = 0;
    }

    void set_next_read_position(uint64_t pos) override {
        read_pos_ = std::min(pos, total_length_);
    }
    uint64_t get_next_read_position() const override { return read_pos_; }
    uint64_t get_total_length() const override { return total_length_; }
    bool is_looping() const override { return looping_; }
    void set_looping(bool should_loop) override { looping_ = should_loop; }

    int prepare_calls = 0;
    int release_calls = 0;
    int block_calls = 0;
    int last_block_size = 0;
    double last_sample_rate = 0.0;

private:
    float value_;
    uint64_t total_length_;
    std::size_t channels_;
    uint64_t read_pos_ = 0;
    bool looping_ = false;
};

} // namespace

TEST_CASE("ConstantSource sanity: emits constant + advances position",
          "[audio][source]") {
    ConstantSource src(0.5f, /*total=*/100, /*channels=*/2);
    Buffer<float> buf(2, 16);
    src.get_next_audio_block(buf.view(), 0, 16);
    for (std::size_t ch = 0; ch < 2; ++ch) {
        for (int i = 0; i < 16; ++i) REQUIRE_THAT(buf.channel(ch)[i], WithinAbs(0.5f, 1e-6f));
    }
    REQUIRE(src.get_next_read_position() == 16);
}

TEST_CASE("PositionableAudioSource seek + looping defaults", "[audio][source]") {
    ConstantSource src(1.0f, 50, 1);
    REQUIRE(src.get_next_read_position() == 0);
    REQUIRE(src.get_total_length() == 50);
    REQUIRE_FALSE(src.is_looping());
    src.set_next_read_position(25);
    REQUIRE(src.get_next_read_position() == 25);
    src.set_next_read_position(9999); // clamped
    REQUIRE(src.get_next_read_position() == 50);
    src.set_looping(true);
    REQUIRE(src.is_looping());
}

TEST_CASE("AudioTransportSource: stopped → silence", "[audio][transport]") {
    ConstantSource src(0.5f, 1000, 2);
    AudioTransportSource t;
    t.set_source(&src);
    t.prepare_to_play(128, 48000.0);
    REQUIRE_FALSE(t.is_playing());
    Buffer<float> buf(2, 128);
    // Pre-fill with garbage so we can verify it's overwritten with zeros.
    for (std::size_t ch = 0; ch < 2; ++ch) {
        for (int i = 0; i < 128; ++i) buf.channel(ch)[i] = 0.99f;
    }
    t.get_next_audio_block(buf.view(), 0, 128);
    for (std::size_t ch = 0; ch < 2; ++ch) {
        for (int i = 0; i < 128; ++i) REQUIRE_THAT(buf.channel(ch)[i], WithinAbs(0.0f, 1e-6f));
    }
}

TEST_CASE("AudioTransportSource: start → emits source audio scaled by gain",
          "[audio][transport]") {
    ConstantSource src(0.5f, 1000, 2);
    AudioTransportSource t;
    t.set_source(&src);
    t.set_gain(0.5f);
    t.prepare_to_play(64, 48000.0); // snaps current_gain → target (0.5)
    t.start();
    REQUIRE(t.is_playing());
    Buffer<float> buf(2, 64);
    t.get_next_audio_block(buf.view(), 0, 64);
    // After prepare_to_play snaps current to target, no ramp needed.
    // Source value 0.5 * gain 0.5 = 0.25 throughout.
    for (std::size_t ch = 0; ch < 2; ++ch) {
        for (int i = 0; i < 64; ++i) REQUIRE_THAT(buf.channel(ch)[i], WithinAbs(0.25f, 1e-6f));
    }
}

TEST_CASE("AudioTransportSource: gain change is sample-accurate ramp",
          "[audio][transport][click-free]") {
    ConstantSource src(1.0f, 10000, 1);
    AudioTransportSource t;
    t.set_source(&src);
    t.prepare_to_play(128, 48000.0);
    t.set_gain(1.0f);
    t.start();
    // Drain one block to settle at gain 1.0.
    Buffer<float> warmup(1, 128);
    t.get_next_audio_block(warmup.view(), 0, 128);

    // Now change target to 0.0 — should ramp across the block.
    t.set_gain(0.0f);
    Buffer<float> ramp(1, 128);
    t.get_next_audio_block(ramp.view(), 0, 128);

    // Ramp uses *= then += step, so sample[0] takes the starting gain
    // (1.0) and sample[1] takes 1.0 + step ≈ 0.992. Last sample takes
    // current_gain + step*127 = 1.0 + (-1/128)*127 ≈ 0.0078.
    REQUIRE_THAT(ramp.channel(0)[0], WithinAbs(1.0f, 1e-6f));
    REQUIRE_THAT(ramp.channel(0)[127], WithinAbs(1.0f / 128.0f, 1e-3f));
    // Adjacent samples differ by ≈ step (click-free).
    for (int i = 1; i < 128; ++i) {
        const float delta = std::fabs(ramp.channel(0)[i] - ramp.channel(0)[i - 1]);
        REQUIRE(delta < 0.05f); // step magnitude bound
    }
}

TEST_CASE("AudioTransportSource: prepare_to_play forwards to source",
          "[audio][transport]") {
    ConstantSource src(1.0f, 100, 1);
    AudioTransportSource t;
    t.set_source(&src);
    t.prepare_to_play(256, 44100.0);
    REQUIRE(src.prepare_calls == 1);
    REQUIRE(src.last_block_size == 256);
    REQUIRE(src.last_sample_rate == 44100.0);
    t.release_resources();
    REQUIRE(src.release_calls == 1);
}

TEST_CASE("AudioTransportSource: position pass-through", "[audio][transport]") {
    ConstantSource src(1.0f, 1000, 1);
    AudioTransportSource t;
    t.set_source(&src);
    REQUIRE(t.get_total_length() == 1000);
    t.set_next_read_position(500);
    REQUIRE(t.get_next_read_position() == 500);
    t.set_looping(true);
    REQUIRE(t.is_looping());
}

TEST_CASE("AudioTransportSource: detached state returns zero / nulls",
          "[audio][transport]") {
    AudioTransportSource t;
    REQUIRE(t.source() == nullptr);
    REQUIRE(t.get_total_length() == 0);
    REQUIRE(t.get_next_read_position() == 0);
    REQUIRE_FALSE(t.is_looping());
    REQUIRE_FALSE(t.is_playing());
    // start() with no source must remain stopped.
    t.start();
    REQUIRE_FALSE(t.is_playing());

    Buffer<float> buf(1, 64);
    for (int i = 0; i < 64; ++i) buf.channel(0)[i] = 0.5f;
    t.get_next_audio_block(buf.view(), 0, 64);
    for (int i = 0; i < 64; ++i) REQUIRE_THAT(buf.channel(0)[i], WithinAbs(0.0f, 1e-6f));
}

TEST_CASE("AudioSourcePlayer: routes source into output, prepares once",
          "[audio][source-player]") {
    ConstantSource src(0.25f, 10000, 2);
    AudioSourcePlayer player;
    player.set_source(&src);
    Buffer<float> buf(2, 128);
    player.audio_callback(buf.view(), 128, 48000.0);
    REQUIRE(src.prepare_calls == 1);
    REQUIRE(src.last_block_size == 128);
    REQUIRE(src.last_sample_rate == 48000.0);
    for (std::size_t ch = 0; ch < 2; ++ch) {
        for (int i = 0; i < 128; ++i) REQUIRE_THAT(buf.channel(ch)[i], WithinAbs(0.25f, 1e-6f));
    }
    // Same params again — no re-prepare.
    player.audio_callback(buf.view(), 128, 48000.0);
    REQUIRE(src.prepare_calls == 1);
}

TEST_CASE("AudioSourcePlayer: re-prepares on sample-rate or block-size change",
          "[audio][source-player]") {
    ConstantSource src(1.0f, 10000, 1);
    AudioSourcePlayer player;
    player.set_source(&src);
    Buffer<float> b1(1, 128);
    player.audio_callback(b1.view(), 128, 48000.0);
    REQUIRE(src.prepare_calls == 1);
    // Sample-rate change → re-prepare.
    player.audio_callback(b1.view(), 128, 96000.0);
    REQUIRE(src.prepare_calls == 2);
    // Larger block-size → re-prepare.
    Buffer<float> b2(1, 256);
    player.audio_callback(b2.view(), 256, 96000.0);
    REQUIRE(src.prepare_calls == 3);
    // Smaller block-size → no re-prepare (last was big enough).
    player.audio_callback(b1.view(), 128, 96000.0);
    REQUIRE(src.prepare_calls == 3);
}

TEST_CASE("AudioSourcePlayer: detached source emits silence",
          "[audio][source-player]") {
    AudioSourcePlayer player;
    Buffer<float> buf(1, 64);
    for (int i = 0; i < 64; ++i) buf.channel(0)[i] = 0.5f;
    player.audio_callback(buf.view(), 64, 48000.0);
    for (int i = 0; i < 64; ++i) REQUIRE_THAT(buf.channel(0)[i], WithinAbs(0.0f, 1e-6f));
}

TEST_CASE("AudioSourcePlayer: gain scales output", "[audio][source-player]") {
    ConstantSource src(0.5f, 10000, 1);
    AudioSourcePlayer player;
    player.set_source(&src);
    player.set_gain(2.0f);
    Buffer<float> buf(1, 32);
    player.audio_callback(buf.view(), 32, 48000.0);
    for (int i = 0; i < 32; ++i) REQUIRE_THAT(buf.channel(0)[i], WithinAbs(1.0f, 1e-6f));
}

TEST_CASE("AudioSourcePlayer: set_source(nullptr) releases the prior source",
          "[audio][source-player]") {
    ConstantSource src(1.0f, 100, 1);
    AudioSourcePlayer player;
    player.set_source(&src);
    Buffer<float> buf(1, 32);
    player.audio_callback(buf.view(), 32, 48000.0);
    REQUIRE(src.prepare_calls == 1);
    REQUIRE(src.release_calls == 0);
    player.set_source(nullptr);
    REQUIRE(src.release_calls == 1);
}

TEST_CASE("AudioSourcePlayer: replacing a prepared source transfers lifecycle",
          "[audio][source-player][lifecycle]") {
    ConstantSource first(0.25f, 1000, 1);
    ConstantSource replacement(0.75f, 1000, 1);
    AudioSourcePlayer player;
    Buffer<float> buf(1, 32);

    player.set_source(&first);
    player.audio_callback(buf.view(), 32, 48000.0);
    REQUIRE(first.prepare_calls == 1);
    REQUIRE(first.release_calls == 0);
    REQUIRE(first.block_calls == 1);

    player.set_source(&replacement);
    REQUIRE(first.release_calls == 1);
    REQUIRE(replacement.prepare_calls == 0);

    player.audio_callback(buf.view(), 32, 48000.0);
    REQUIRE(replacement.prepare_calls == 1);
    REQUIRE(replacement.last_block_size == 32);
    REQUIRE(replacement.last_sample_rate == 48000.0);
    REQUIRE(replacement.block_calls == 1);
    REQUIRE(first.block_calls == 1);
    for (float sample : buf.channel(0))
        REQUIRE_THAT(sample, WithinAbs(0.75f, 1e-6f));

    player.audio_callback(buf.view(), 32, 48000.0);
    REQUIRE(replacement.prepare_calls == 1);
    REQUIRE(replacement.block_calls == 2);
    REQUIRE(first.release_calls == 1);
}

TEST_CASE("AudioSourcePlayer: release() works without nulling source",
          "[audio][source-player]") {
    ConstantSource src(1.0f, 100, 1);
    AudioSourcePlayer player;
    player.set_source(&src);
    Buffer<float> buf(1, 16);
    player.audio_callback(buf.view(), 16, 48000.0);
    player.release();
    REQUIRE(src.release_calls == 1);
    // Next callback re-prepares.
    player.audio_callback(buf.view(), 16, 48000.0);
    REQUIRE(src.prepare_calls == 2);
}

TEST_CASE("AudioTransportSource: continues ramp toward target even when stopped",
          "[audio][transport]") {
    // If gain is changed while stopped, the transport caches the new
    // target as `current` so resuming doesn't pop.
    ConstantSource src(1.0f, 10000, 1);
    AudioTransportSource t;
    t.set_source(&src);
    t.prepare_to_play(64, 48000.0);
    t.set_gain(0.0f); // target while stopped
    Buffer<float> silent(1, 64);
    t.get_next_audio_block(silent.view(), 0, 64); // produces silence
    REQUIRE_THAT(t.current_gain(), WithinAbs(0.0f, 1e-6f));
    // Now start; gain stays at 0 (target unchanged).
    t.start();
    Buffer<float> still_silent(1, 64);
    t.get_next_audio_block(still_silent.view(), 0, 64);
    for (int i = 0; i < 64; ++i) {
        REQUIRE_THAT(still_silent.channel(0)[i], WithinAbs(0.0f, 1e-6f));
    }
}

TEST_CASE("AudioFormatReaderSource preserves prepared playback across block shapes",
          "[audio][source][format-reader][rt-safety]") {
    REQUIRE(pulp::test::RtAllocationProbe::self_check());
    for (int rate : {44100, 48000, 96000, 192000}) {
        CAPTURE(rate);
        const auto path = fr_tmp_wav();
        AudioFileData data;
        data.sample_rate = rate;
        data.channels.resize(1);
        data.channels[0].resize(257);
        for (int i = 0; i < 257; ++i)
            data.channels[0][i] = 0.25f * std::sin(6.283185307179586 * 997 * i / rate);
        REQUIRE(write_wav_file(path.string(), data));
        auto reader = std::make_shared<MemoryMappedAudioReader>();
        REQUIRE(reader->open(path.string()));
        AudioFormatReaderSource source(reader);
        REQUIRE(source.prepare_file());
        source.prepare_to_play(1025, rate);
        source.set_looping(true);
        // File decoding is separate from the host callback lifecycle.
        Buffer<float> warm(1, 257);
        source.get_next_audio_block(warm.view(), 0, 257);

        constexpr int frames = 1025;
        Buffer<float> whole(3, frames + 2), split(3, frames + 2), reset(3, frames + 2);
        const auto render = [&](Buffer<float>& buffer, bool partitioned) {
            for (std::size_t ch = 0; ch < buffer.num_channels(); ++ch)
                std::fill(buffer.channel(ch).begin(), buffer.channel(ch).end(), -9.0f);
            source.set_next_read_position(0);
            std::size_t allocations = 0;
            {
                pulp::test::RtAllocationProbe probe;
                source.get_next_audio_block(buffer.view(), 1, 0);
                const int chunks[] = {1, 17, 63, 3, 511};
                for (int at = 0, block = 0; at < frames; ++block) {
                    const int count =
                        partitioned ? std::min(chunks[block % 5], frames - at) : frames;
                    source.get_next_audio_block(buffer.view(), 1 + at, count);
                    at += count;
                }
                allocations = probe.allocation_count();
            }
            INFO("callback allocations=" << allocations);
            CHECK(allocations == 0);
            REQUIRE(source.get_next_read_position() == frames % 257);
            for (std::size_t ch = 0; ch < buffer.num_channels(); ++ch) {
                REQUIRE(buffer.channel(ch).front() == -9.0f);
                REQUIRE(buffer.channel(ch).back() == -9.0f);
                for (int i = 0; i < frames; ++i) {
                    const float expected = ch == 0 ? data.channels[0][i % 257] : 0.0f;
                    REQUIRE_THAT(buffer.channel(ch)[i + 1], WithinAbs(expected, 4.0e-5));
                }
            }
        };
        render(whole, false);
        render(split, true);
        source.release_resources();
        source.prepare_to_play(1025, rate);
        render(reset, true);
        for (std::size_t ch = 0; ch < 3; ++ch)
            for (int i = 0; i < frames + 2; ++i) {
                REQUIRE(whole.channel(ch)[i] == split.channel(ch)[i]);
                REQUIRE(whole.channel(ch)[i] == reset.channel(ch)[i]);
            }
        source.set_reader(nullptr);
        std::size_t allocations = 0;
        {
            pulp::test::RtAllocationProbe probe;
            source.get_next_audio_block(whole.view(), 1, 1);
            allocations = probe.allocation_count();
        }
        REQUIRE(allocations == 0);
        for (std::size_t ch = 0; ch < 3; ++ch)
            REQUIRE(whole.channel(ch)[1] == 0.0f);
        reader->close();
        std::filesystem::remove(path);
    }
}

TEST_CASE("AudioFormatReaderSource silences an unprepared reader channel change",
          "[audio][source][format-reader][rt-safety]") {
    const auto path = fr_tmp_wav();
    AudioFileData data;
    data.sample_rate = 48000;
    data.channels.resize(2);
    for (auto& channel : data.channels)
        channel.assign(32, 0.25f);
    REQUIRE(write_wav_file(path.string(), data));

    // Prepare before opening the reader. No file snapshot exists until the
    // reader is explicitly prepared after opening.
    auto reader = std::make_shared<MemoryMappedAudioReader>();
    AudioFormatReaderSource source(reader);
    source.prepare_to_play(32, 48000.0);
    REQUIRE(reader->open(path.string()));

    Buffer<float> output(2, 32);
    for (std::size_t channel = 0; channel < output.num_channels(); ++channel)
        std::fill(output.channel(channel).begin(), output.channel(channel).end(), -1.0f);
    {
        pulp::test::RtAllocationProbe probe;
        source.get_next_audio_block(output.view(), 0, 32);
        REQUIRE(probe.allocation_count() == 0);
    }
    for (std::size_t channel = 0; channel < output.num_channels(); ++channel)
        for (float sample : output.channel(channel))
            REQUIRE(sample == 0.0f);

    reader->close();
    std::filesystem::remove(path);
}
