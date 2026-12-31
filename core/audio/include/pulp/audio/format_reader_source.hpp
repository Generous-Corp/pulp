#pragma once

/// @file format_reader_source.hpp
/// `AudioFormatReaderSource` — wraps a `MemoryMappedAudioReader` as
/// a seekable `PositionableAudioSource`.

#include <pulp/audio/mmap_reader.hpp>
#include <pulp/audio/source.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace pulp::audio {

/// Plays back a `MemoryMappedAudioReader` as a `PositionableAudioSource`.
/// Read position is tracked in frames from the start of the file.
/// Loops back to 0 when `set_looping(true)` is set and the read head
/// reaches the end. Past-end reads on non-looping sources fill the
/// remainder of the requested block with silence.
/// Call prepare_file() off the audio thread after opening or replacing the reader.
/// The AudioSource lifecycle methods only retain and play that snapshot, so a
/// host callback may safely re-prepare the source.
class AudioFormatReaderSource : public PositionableAudioSource {
  public:
    AudioFormatReaderSource() = default;

    ~AudioFormatReaderSource() override {
        publish_snapshot(nullptr);
        while (active_callbacks_.load(std::memory_order_seq_cst) != 0)
            std::this_thread::yield();
        std::lock_guard<std::mutex> lock(publish_mutex_);
        reclaim_retired_snapshots();
    }

    explicit AudioFormatReaderSource(std::shared_ptr<MemoryMappedAudioReader> reader)
        : reader_(std::move(reader)) {}

    void set_reader(std::shared_ptr<MemoryMappedAudioReader> reader) {
        reader_ = std::move(reader);
        publish_snapshot(nullptr);
        read_pos_.store(0, std::memory_order_relaxed);
    }

    /// Non-owning accessor — useful when the caller already owns the
    /// reader and wants to query info / metadata.
    MemoryMappedAudioReader* reader() const {
        return reader_.get();
    }

    // ── AudioSource ────────────────────────────────────────────────────────

    /// Decode and retain the reader's immutable file snapshot. This is a
    /// control-thread operation and must not be called from an audio callback.
    bool prepare_file() {
        if (!reader_)
            return false;
        auto decoded = reader_->read_all();
        if (!decoded)
            return false;
        auto snapshot = std::make_unique<PreparedSnapshot>();
        snapshot->length = decoded->num_frames();
        snapshot->data = std::move(*decoded);
        publish_snapshot(snapshot.release());
        return true;
    }

    void prepare_to_play(int /*samples_per_block*/, double /*sample_rate*/) override {}

    void release_resources() override {}

    void get_next_audio_block(BufferView<float> out, int start_sample, int num_samples) override {
        if (num_samples <= 0 || out.num_channels() == 0)
            return;
        CallbackSnapshot callback_snapshot(*this);
        const auto* snapshot = callback_snapshot.snapshot;
        const auto num_channels = static_cast<uint32_t>(out.num_channels());
        if (!snapshot) {
            zero_fill(out, num_channels, start_sample, num_samples);
            return;
        }
        const uint64_t length = snapshot->length;
        auto read_pos = read_pos_.load(std::memory_order_relaxed);
        int frames_filled = 0;
        while (frames_filled < num_samples) {
            const int remaining = num_samples - frames_filled;
            uint64_t available = 0;
            if (length > read_pos)
                available = length - read_pos;
            const int chunk =
                (length == 0)
                    ? remaining
                    : std::min<int>(remaining, static_cast<int>(std::min<uint64_t>(
                                                   available, static_cast<uint64_t>(remaining))));
            if (chunk <= 0) {
                if (looping_ && length > 0) {
                    read_pos = 0;
                    continue;
                }
                zero_fill(out, num_channels, start_sample + frames_filled,
                          num_samples - frames_filled);
                read_pos_.store(read_pos, std::memory_order_relaxed);
                return;
            }
            for (uint32_t c = 0; c < num_channels; ++c) {
                float* destination = out.channel_ptr(c) + start_sample + frames_filled;
                int copied = 0;
                if (c < snapshot->data.channels.size()) {
                    const auto& source = snapshot->data.channels[c];
                    if (read_pos < source.size()) {
                        const auto offset = static_cast<std::size_t>(read_pos);
                        copied =
                            static_cast<int>(std::min<std::size_t>(chunk, source.size() - offset));
                        std::copy_n(source.data() + offset, copied, destination);
                    }
                }
                std::fill_n(destination + copied, chunk - copied, 0.0f);
            }
            read_pos += static_cast<uint64_t>(chunk);
            frames_filled += chunk;
            if (looping_ && length > 0 && read_pos >= length) {
                read_pos = 0;
            }
        }
        read_pos_.store(read_pos, std::memory_order_relaxed);
    }

    // ── PositionableAudioSource ────────────────────────────────────────────

    void set_next_read_position(uint64_t new_position) override {
        const uint64_t length = get_total_length();
        if (length > 0 && new_position > length)
            new_position = length;
        read_pos_.store(new_position, std::memory_order_relaxed);
    }

    uint64_t get_next_read_position() const override {
        return read_pos_.load(std::memory_order_relaxed);
    }

    uint64_t get_total_length() const override {
        CallbackSnapshot callback_snapshot(*this);
        if (callback_snapshot.snapshot)
            return callback_snapshot.snapshot->length;
        return 0;
    }

    bool is_looping() const override {
        return looping_;
    }
    void set_looping(bool should_loop) override {
        looping_ = should_loop;
    }

  private:
    struct PreparedSnapshot {
        AudioFileData data;
        uint64_t length = 0;
    };

    static_assert(std::atomic<PreparedSnapshot*>::is_always_lock_free);
    static_assert(std::atomic<uint32_t>::is_always_lock_free);

    struct CallbackSnapshot {
        explicit CallbackSnapshot(const AudioFormatReaderSource& owner) : owner(owner) {
            owner.active_callbacks_.fetch_add(1, std::memory_order_seq_cst);
            snapshot = owner.published_snapshot_.load(std::memory_order_seq_cst);
        }

        ~CallbackSnapshot() {
            owner.active_callbacks_.fetch_sub(1, std::memory_order_seq_cst);
        }

        const AudioFormatReaderSource& owner;
        const PreparedSnapshot* snapshot = nullptr;
    };

    static void delete_snapshot(PreparedSnapshot* snapshot) {
        delete snapshot;
    }

    void publish_snapshot(PreparedSnapshot* replacement) {
        std::lock_guard<std::mutex> lock(publish_mutex_);
        auto* previous = published_snapshot_.exchange(replacement, std::memory_order_seq_cst);
        if (previous != nullptr)
            retired_snapshots_.push_back(previous);
        reclaim_retired_snapshots();
    }

    void reclaim_retired_snapshots() {
        if (active_callbacks_.load(std::memory_order_seq_cst) != 0)
            return;
        for (auto* snapshot : retired_snapshots_)
            delete_snapshot(snapshot);
        retired_snapshots_.clear();
    }

    static void zero_fill(BufferView<float>& out, uint32_t num_channels, int start, int count) {
        for (uint32_t c = 0; c < num_channels; ++c) {
            float* p = out.channel_ptr(c) + start;
            for (int i = 0; i < count; ++i)
                p[i] = 0.0f;
        }
    }

    std::shared_ptr<MemoryMappedAudioReader> reader_;
    mutable std::atomic<PreparedSnapshot*> published_snapshot_{nullptr};
    mutable std::atomic<uint32_t> active_callbacks_{0};
    std::mutex publish_mutex_;
    std::vector<PreparedSnapshot*> retired_snapshots_;
    std::atomic<uint64_t> read_pos_{0};
    bool looping_ = false;
};

} // namespace pulp::audio
