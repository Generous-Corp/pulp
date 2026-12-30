// Every block that the executor collects can be taken once and released once.
// Built by test_shared_io_claim_x86_64.sh without the test framework, so that
// an arm64 build can also run it as an x86_64 program.
#include "detail/shared_io_convolution_executor.hpp"

#include <array>
#include <cstdint>
#include <cstdio>

using Executor = pulp::gpu_audio::detail::SharedIoConvolutionExecutor;

int main() {
    constexpr std::uint32_t capacity = 3;
    Executor executor;
    if (!executor.prepare(
            {.capacity = capacity, .channels = 1, .block = 2, .fft_size = 4, .ir_length = 3}, 7,
            0)) {
        std::puts("prepare failed");
        return 2;
    }
    int failures = 0;
    const auto check = [&](bool ok, const char* what, std::uint64_t sequence) {
        if (!ok) {
            std::printf("block %llu: %s\n", static_cast<unsigned long long>(sequence), what);
            ++failures;
        }
    };
    for (std::uint64_t sequence = 0; sequence < 4 * capacity; ++sequence) {
        const std::array<float, 8> time{1, 0, 2, 0, 0, 0, 0, 0};
        check(executor.record_terminal(7, sequence, Executor::Terminal::Success, time),
              "not recorded", sequence);
        check(executor.collect() == 1, "not collected", sequence);
        const auto taken = executor.take_ready(sequence);
        check(taken.size() == 2 && taken[0] == 1 && taken[1] == 2, "not taken", sequence);
        check(executor.take_ready(sequence).empty(), "taken twice", sequence);
        check(executor.release_ready(sequence), "not released", sequence);
        check(!executor.release_ready(sequence), "released twice", sequence);
    }
    return failures == 0 ? 0 : 1;
}
