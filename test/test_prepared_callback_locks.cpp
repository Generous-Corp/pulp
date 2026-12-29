#include "harness/rt_allocation_probe.hpp"
#include "native_components/rt_test_scope.hpp"

#include <pulp/audio/instrument_envelope.hpp>
#include <pulp/signal/audio_matrix_mixer.hpp>
#include <pulp/signal/convolver.hpp>
#include <pulp/signal/path_latency_aligner.hpp>
#include <pulp/signal/path_switcher.hpp>
#include <pulp/signal/resampler.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <array>
#include <cerrno>
#include <cmath>
#include <limits>
#include <mutex>
#include <new>
#include <pthread.h>
#include <span>
#include <thread>
#include <vector>

using Catch::Matchers::WithinAbs;
using pulp::native_components::test::RtLockAttemptProbe;

#if defined(__APPLE__)
extern "C" void pulp_test_set_lock_observer(void (*observer)() noexcept) noexcept;
#endif

namespace {
void enable_lock_observation() {
#if defined(__APPLE__)
    pulp_test_set_lock_observer(pulp::native_components::test::rt_test_record_lock_attempt);
#endif
}

struct Counts {
    std::size_t allocations = 0;
    std::size_t locks = 0;
};

template <typename Callback> Counts measure(Callback&& callback) {
    enable_lock_observation();
    pulp::test::RtAllocationProbe allocations;
    RtLockAttemptProbe locks;
    callback();
    return {allocations.allocation_count(), locks.lock_attempts()};
}

void require_clean(Counts counts) {
    INFO("operator-new allocations=" << counts.allocations
                                     << " pthread lock attempts=" << counts.locks);
    REQUIRE(counts.allocations == 0);
    REQUIRE(counts.locks == 0);
}
} // namespace

TEST_CASE("Callback probe detects allocation and mutex controls", "[rt-safety][callback-locks]") {
    require_clean(measure([] {}));
    void* pointer = nullptr;
    const auto allocation = measure([&] { pointer = ::operator new(73); });
    ::operator delete(pointer);
    REQUIRE(allocation.allocations == 1);
    REQUIRE(allocation.locks == 0);

    std::mutex mutex;
    const auto locking = measure([&] {
        mutex.lock();
        mutex.unlock();
    });
    REQUIRE(locking.locks == 1);
    REQUIRE(locking.allocations == 0);
    require_clean(measure([] {}));
}

TEST_CASE("Lock probe covers each intercepted pthread entry point", "[rt-safety][callback-locks]") {
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_rwlock_t rwlock = PTHREAD_RWLOCK_INITIALIZER;
    int result = -1;
    for (int operation = 0; operation != 4; ++operation) {
        const auto counts = measure([&] {
            switch (operation) {
            case 0:
                result = pthread_mutex_lock(&mutex);
                break;
            case 1:
                result = pthread_mutex_trylock(&mutex);
                break;
            case 2:
                result = pthread_rwlock_rdlock(&rwlock);
                break;
            case 3:
                result = pthread_rwlock_wrlock(&rwlock);
                break;
            }
        });
        // Release before assertions so a failed count never strands the lock.
        const int unlocked =
            operation < 2 ? pthread_mutex_unlock(&mutex) : pthread_rwlock_unlock(&rwlock);
        REQUIRE(result == 0);
        REQUIRE(unlocked == 0);
        REQUIRE(counts.locks == 1);
    }
    REQUIRE(pthread_mutex_lock(&mutex) == 0);
    const auto busy = measure([&] { result = pthread_mutex_trylock(&mutex); });
    REQUIRE(pthread_mutex_unlock(&mutex) == 0);
    REQUIRE(result == EBUSY);
    REQUIRE(busy.locks == 1);
    REQUIRE(pthread_mutex_destroy(&mutex) == 0);
    REQUIRE(pthread_rwlock_destroy(&rwlock) == 0);
}

TEST_CASE("Lock probes restore nested scopes and stay thread local",
          "[rt-safety][callback-locks]") {
    std::mutex mutex;
    enable_lock_observation();
    std::size_t inner_count = 0;
    std::size_t worker_count = 0;
    RtLockAttemptProbe outer;
    {
        RtLockAttemptProbe inner;
        mutex.lock();
        mutex.unlock();
        inner_count = inner.lock_attempts();
    }
    const auto before_worker = outer.lock_attempts();
    std::thread worker([&] {
        RtLockAttemptProbe probe;
        mutex.lock();
        mutex.unlock();
        worker_count = probe.lock_attempts();
    });
    worker.join();
    const auto after_worker = outer.lock_attempts();
    mutex.lock();
    mutex.unlock();
    const auto after_restore = outer.lock_attempts();
    REQUIRE(inner_count == 1);
    REQUIRE(worker_count == 1);
    REQUIRE(before_worker == 0);
    REQUIRE(after_worker == 0);
    REQUIRE(after_restore == 1);
}

TEST_CASE("Prepared matrix callbacks have no allocation or lock attempts",
          "[rt-safety][callback-locks][routing]") {
    pulp::signal::AudioMatrixMixer matrix;
    REQUIRE(matrix.set_dimensions(2, 1));
    REQUIRE(matrix.prepare(64));
    REQUIRE(matrix.set_gain(0, 0, 0.5f));
    REQUIRE(matrix.set_gain(0, 1, -0.25f));
    std::array<float, 64> left{}, right{}, output{};
    left.fill(0.5f);
    right.fill(-0.25f);
    const float* inputs[] = {left.data(), right.data()};
    float* outputs[] = {output.data()};
    for (std::size_t frames : {0u, 1u, 64u, 7u, 32u}) {
        bool accepted = false;
        require_clean(measure([&] { accepted = matrix.process(inputs, 2, outputs, 1, frames); }));
        REQUIRE(accepted);
        for (std::size_t i = 0; i < frames; ++i)
            REQUIRE(output[i] == 0.3125f);
    }
    require_clean(measure([&] { matrix.reset(); }));
    require_clean(measure([&] { matrix.process(inputs, 2, outputs, 1, 64); }));
    REQUIRE(output.back() == 0.3125f);
}

TEST_CASE("Prepared envelope callbacks have no allocation or lock attempts",
          "[rt-safety][callback-locks][envelope]") {
    for (double rate : {44100.0, 48000.0, 96000.0, 192000.0}) {
        pulp::audio::AhdsrEnvelope envelope;
        REQUIRE(envelope.prepare({.sample_rate = rate,
                                  .attack_seconds = 0.001,
                                  .hold_seconds = 0.001,
                                  .decay_seconds = 0.001,
                                  .sustain_level = 0.5,
                                  .release_seconds = 0.001}));
        std::array<float, 64> output{};
        require_clean(measure([&] { envelope.note_on(); }));
        for (int cycle = 0; cycle < 16; ++cycle) {
            for (std::size_t frames : {0u, 1u, 64u, 7u, 32u}) {
                require_clean(measure([&] { envelope.render(std::span(output).first(frames)); }));
                for (std::size_t i = 0; i < frames; ++i) {
                    REQUIRE(output[i] >= 0.0f);
                    REQUIRE(output[i] <= 1.0f);
                }
            }
        }
        REQUIRE(envelope.stage() == pulp::audio::EnvelopeStage::Sustain);
        REQUIRE(output[31] == 0.5f);
        require_clean(measure([&] {
            envelope.note_off();
            for (int block = 0; block < 4; ++block)
                envelope.render(output);
        }));
        REQUIRE(envelope.stage() == pulp::audio::EnvelopeStage::Idle);
        REQUIRE(output.back() == 0.0f);
        require_clean(measure([&] {
            envelope.note_on();
            envelope.reset();
            envelope.render(output);
        }));
        for (float value : output)
            REQUIRE(value == 0.0f);
    }
}

TEST_CASE("Prepared resampler callbacks have no allocation or lock attempts",
          "[rt-safety][callback-locks][resampler]") {
    for (double rate : {44100.0, 48000.0, 96000.0, 192000.0}) {
        pulp::signal::Resampler resampler;
        resampler.prepare(rate, 48000.0, 1, 64);
        std::array<float, 64> input{};
        input.fill(0.5f);
        std::vector<float> output(resampler.max_output_for(input.size()));
        std::size_t produced = 0;
        for (int block = 0; block < 24; ++block) {
            for (std::size_t frames : {0u, 1u, 64u, 7u, 32u}) {
                require_clean(measure([&] {
                    produced = resampler.process_block_mono(input.data(), frames, output.data(),
                                                            output.size());
                }));
                REQUIRE(produced <= output.size());
                for (std::size_t i = 0; i < produced; ++i)
                    REQUIRE(std::isfinite(output[i]));
            }
        }
        REQUIRE(produced > 0);
        REQUIRE_THAT(output[produced - 1], WithinAbs(0.5f, 1e-3f));
        input.fill(0.0f);
        require_clean(measure([&] {
            resampler.set_ratio(48000.0, rate);
            resampler.reset();
            produced = resampler.process_block_mono(input.data(), input.size(), output.data(),
                                                    output.size());
        }));
        REQUIRE(produced > 0);
        for (std::size_t i = 0; i < produced; ++i)
            REQUIRE(output[i] == 0.0f);
    }
}

TEST_CASE("Prepared convolution callbacks have no allocation or lock attempts",
          "[rt-safety][callback-locks][convolver]") {
    for (std::size_t block : {1u, 16u, 64u}) {
        pulp::signal::PartitionedConvolver convolver;
        std::vector<float> ir(block * 3 + 1, 0.0f);
        ir[0] = 0.5f;
        ir[block] = 0.25f;
        ir[block * 2] = -0.125f;
        convolver.load_ir(ir.data(), ir.size(), block);
        std::vector<float> input(block, 1.0f), output(block, -1.0f);
        for (int index = 0; index < 8; ++index) {
            require_clean(measure([&] { convolver.process(input.data(), output.data(), block); }));
            const float expected = index == 0 ? 0.5f : (index == 1 ? 0.75f : 0.625f);
            for (float value : output)
                REQUIRE_THAT(value, WithinAbs(expected, 1e-5f));
        }
        for (std::size_t frames : {std::size_t{0}, block - 1}) {
            require_clean(measure([&] { convolver.process(input.data(), output.data(), frames); }));
            for (std::size_t i = 0; i < frames; ++i)
                REQUIRE(output[i] == 0.0f);
        }
        require_clean(measure([&] {
            convolver.reset();
            convolver.process(input.data(), output.data(), block);
        }));
        for (float value : output)
            REQUIRE_THAT(value, WithinAbs(0.5f, 1e-5f));
    }
}

TEST_CASE("Prepared path switching and alignment have no lock attempts",
          "[rt-safety][callback-locks][routing]") {
    pulp::signal::ClickFreePathSwitcher switcher;
    REQUIRE(switcher.configure(2, 0, 16));
    pulp::signal::PathLatencyAligner aligner;
    REQUIRE(aligner.prepare(2, 1, 8, 64));
    REQUIRE(aligner.configure_latencies(std::array<std::size_t, 2>{0, 8}));
    std::array<float, 64> first{}, second{}, mixed{}, aligned_first{}, aligned_second{};
    first.fill(0.5f);
    second.fill(-0.25f);
    const float* inputs[] = {first.data(), second.data()};
    float* outputs[] = {aligned_first.data(), aligned_second.data()};
    bool accepted = false;
    require_clean(measure([&] { accepted = switcher.request_path(1); }));
    REQUIRE(accepted);
    for (std::size_t frames : {0u, 1u, 64u, 7u, 32u}) {
        require_clean(
            measure([&] { accepted = switcher.process(inputs, 2, mixed.data(), frames); }));
        REQUIRE(accepted);
        require_clean(measure([&] { accepted = aligner.process(inputs, 2, outputs, 2, frames); }));
        REQUIRE(accepted);
    }
    REQUIRE(mixed[31] == -0.25f);
    REQUIRE(aligned_first[31] == 0.5f);
    REQUIRE(aligned_second[31] == -0.25f);
    require_clean(measure([&] {
        switcher.reset();
        aligner.reset();
        aligner.process(inputs, 2, outputs, 2, 64);
    }));
    for (std::size_t i = 0; i < 8; ++i)
        REQUIRE(aligned_first[i] == 0.0f);
    REQUIRE(aligned_first[8] == 0.5f);
}

TEST_CASE("Prepared callbacks recover after nonfinite samples and reset",
          "[rt-safety][callback-locks][nonfinite]") {
    for (float bad :
         {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        pulp::signal::Resampler resampler;
        resampler.prepare(48000.0, 48000.0, 1, 64);
        pulp::signal::PartitionedConvolver convolver;
        const float ir[] = {1.0f};
        convolver.load_ir(ir, 1, 64);
        std::array<float, 64> input{}, convolved{};
        std::array<float, 72> resampled{};
        input.fill(bad);
        std::size_t produced = 0;
        require_clean(measure([&] {
            produced = resampler.process_block_mono(input.data(), 64, resampled.data(), 72);
            convolver.process(input.data(), convolved.data(), 64);
        }));
        REQUIRE(produced > 1);
        REQUIRE_FALSE(std::isfinite(resampled[produced - 1]));
        REQUIRE_FALSE(std::isfinite(convolved.back()));
        input.fill(0.0f);
        require_clean(measure([&] {
            resampler.reset();
            convolver.reset();
            produced = resampler.process_block_mono(input.data(), 64, resampled.data(), 72);
            convolver.process(input.data(), convolved.data(), 64);
        }));
        for (std::size_t i = 0; i < produced; ++i)
            REQUIRE(resampled[i] == 0.0f);
        for (float value : convolved)
            REQUIRE(value == 0.0f);
    }
}
