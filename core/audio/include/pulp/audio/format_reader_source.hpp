#pragma once

/// @file format_reader_source.hpp
/// `AudioFormatReaderSource` — wraps a `MemoryMappedAudioReader` as
/// a seekable `PositionableAudioSource`.

#include <pulp/audio/mmap_reader.hpp>
#include <pulp/audio/source.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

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

    explicit AudioFormatReaderSource(std::shared_ptr<MemoryMappedAudioReader> reader)
        : reader_(std::move(reader)) {}

    void set_reader(std::shared_ptr<MemoryMappedAudioReader> reader) {
        reader_ = std::move(reader);
        read_pos_ = 0;
        prepared_data_.reset();
        prepared_length_ = 0;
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
        prepared_length_ = decoded->num_frames();
        prepared_data_ = std::move(decoded);
        return true;
    }

    void prepare_to_play(int /*samples_per_block*/, double /*sample_rate*/) override {}

    void release_resources() override {}

    void get_next_audio_block(BufferView<float> out, int start_sample, int num_samples) override {
        if (num_samples <= 0 || out.num_channels() == 0)
            return;
        const auto num_channels = static_cast<uint32_t>(out.num_channels());
        if (!prepared_data_) {
            zero_fill(out, num_channels, start_sample, num_samples);
            return;
        }
        const uint64_t length = prepared_length_;
        int frames_filled = 0;
        while (frames_filled < num_samples) {
            const int remaining = num_samples - frames_filled;
            uint64_t available = 0;
            if (length > read_pos_)
                available = length - read_pos_;
            const int chunk =
                (length == 0)
                    ? remaining
                    : std::min<int>(remaining, static_cast<int>(std::min<uint64_t>(
                                                   available, static_cast<uint64_t>(remaining))));
            if (chunk <= 0) {
                if (looping_ && length > 0) {
                    read_pos_ = 0;
                    continue;
                }
                zero_fill(out, num_channels, start_sample + frames_filled,
                          num_samples - frames_filled);
                return;
            }
            for (uint32_t c = 0; c < num_channels; ++c) {
                float* destination = out.channel_ptr(c) + start_sample + frames_filled;
                int copied = 0;
                if (c < prepared_data_->channels.size()) {
                    const auto& source = prepared_data_->channels[c];
                    if (read_pos_ < source.size()) {
                        const auto offset = static_cast<std::size_t>(read_pos_);
                        copied =
                            static_cast<int>(std::min<std::size_t>(chunk, source.size() - offset));
                        std::copy_n(source.data() + offset, copied, destination);
                    }
                }
                std::fill_n(destination + copied, chunk - copied, 0.0f);
            }
            read_pos_ += static_cast<uint64_t>(chunk);
            frames_filled += chunk;
            if (looping_ && length > 0 && read_pos_ >= length) {
                read_pos_ = 0;
            }
        }
    }

    // ── PositionableAudioSource ────────────────────────────────────────────

    void set_next_read_position(uint64_t new_position) override {
        const uint64_t length = get_total_length();
        if (length > 0 && new_position > length)
            new_position = length;
        read_pos_ = new_position;
    }

    uint64_t get_next_read_position() const override {
        return read_pos_;
    }

    uint64_t get_total_length() const override {
        if (prepared_data_)
            return prepared_length_;
        if (!reader_)
            return 0;
        return reader_->info().num_frames;
    }

    bool is_looping() const override {
        return looping_;
    }
    void set_looping(bool should_loop) override {
        looping_ = should_loop;
    }

  private:
    static void zero_fill(BufferView<float>& out, uint32_t num_channels, int start, int count) {
        for (uint32_t c = 0; c < num_channels; ++c) {
            float* p = out.channel_ptr(c) + start;
            for (int i = 0; i < count; ++i)
                p[i] = 0.0f;
        }
    }

    std::shared_ptr<MemoryMappedAudioReader> reader_;
    std::optional<AudioFileData> prepared_data_;
    uint64_t prepared_length_ = 0;
    uint64_t read_pos_ = 0;
    bool looping_ = false;
};

} // namespace pulp::audio
