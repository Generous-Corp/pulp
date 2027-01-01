#include "detail/dawn_shared_io_provider.hpp"
#include "detail/dawn_shared_io_wavenet_program.hpp"
#include "detail/shared_io_compute_plan.hpp"
#include "detail/shared_io_wavenet_spec.hpp"
#include "support/dawn_transfer_call_counter.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

#ifndef PULP_GPU_AUDIO_EXPECTED_DAWN_SHA
#define PULP_GPU_AUDIO_EXPECTED_DAWN_SHA ""
#endif

namespace {

using namespace pulp::gpu_audio::detail;

// This probe owns the single Dawn dispatcher. Intercept only the next reset
// registration and keep the native future, callback mode and both userdata words.
struct ResetCompletion {
    WGPUQueueWorkDoneStatus outcome;
    WGPUQueueWorkDoneCallbackInfo original{};
    std::optional<WGPUQueueWorkDoneStatus> received{};

    void deliver(WGPUQueueWorkDoneStatus status, WGPUStringView message) {
        auto callback = std::exchange(original.callback, nullptr);
        callback(status, message, original.userdata1, original.userdata2);
    }
};

ResetCompletion* next_reset = nullptr;
// Delay delivery of all three successful native scope callbacks. The native
// device still pops every scope, and failures always reach the original hook.
struct DelayedScopes {
    struct Completion {
        WGPUPopErrorScopeCallbackInfo original{};
        bool received = false;
        void deliver() {
            auto callback = std::exchange(original.callback, nullptr);
            callback(WGPUPopErrorScopeStatus_Success, WGPUErrorType_NoError, {}, original.userdata1,
                     original.userdata2);
        }
    };
    std::array<Completion, 3> callbacks{};
    std::size_t calls = 0;
    bool ready() const {
        return calls == callbacks.size() && std::all_of(callbacks.begin(), callbacks.end(),
                                                        [](const auto& c) { return c.received; });
    }
    ~DelayedScopes() {
        for (auto& completion : callbacks)
            if (completion.received && completion.original.callback)
                completion.deliver();
    }
};
DelayedScopes* delayed_scopes = nullptr;

WGPUFuture pop_error_scope(WGPUDevice device, WGPUPopErrorScopeCallbackInfo info) {
    if (auto* scopes = delayed_scopes) {
        const auto index = scopes->calls++;
        if (index < scopes->callbacks.size()) {
            auto& completion = scopes->callbacks[index];
            completion.original = info;
            info.userdata1 = &completion;
            info.userdata2 = nullptr;
            info.callback = [](WGPUPopErrorScopeStatus status, WGPUErrorType type,
                               WGPUStringView message, void* data, void*) {
                auto& result = *static_cast<DelayedScopes::Completion*>(data);
                if (status == WGPUPopErrorScopeStatus_Success && type == WGPUErrorType_NoError) {
                    result.received = true;
                } else {
                    auto callback = std::exchange(result.original.callback, nullptr);
                    callback(status, type, message, result.original.userdata1,
                             result.original.userdata2);
                }
            };
        }
    }
    return dawn::native::GetProcs().devicePopErrorScope(device, info);
}

WGPUFuture on_submitted_work_done(WGPUQueue queue, WGPUQueueWorkDoneCallbackInfo info) {
    if (auto* reset = std::exchange(next_reset, nullptr)) {
        reset->original = info;
        info.userdata1 = reset;
        info.userdata2 = nullptr;
        info.callback = [](WGPUQueueWorkDoneStatus status, WGPUStringView message, void* data,
                           void*) {
            auto& completion = *static_cast<ResetCompletion*>(data);
            completion.received = status;
            // Never mask a native failure. Hold a real success for late delivery
            // or substitute the requested failure at the C callback boundary.
            if (status != WGPUQueueWorkDoneStatus_Success)
                completion.deliver(status, message);
            else if (completion.outcome != WGPUQueueWorkDoneStatus_Success)
                completion.deliver(completion.outcome, message);
        };
    }
    return dawn::native::GetProcs().queueOnSubmittedWorkDone(queue, info);
}

struct Fixture {
    // A deliberately mixed dilation pair. With kernel=2 the two causal pads are
    // one and four samples; with block_size=2 their column rings hold 4 and 8
    // columns (16 and 32 bytes), and the final ring 2 columns (8 bytes).
    std::array<std::uint32_t, 2> dilations{1, 4};
    WavenetLayerSpec layer{
        .input_size = 1,
        .condition_size = 1,
        .channels = 1,
        .kernel = 2,
        .head_size = 1,
        .gated = 0,
        .head_bias = 0,
        .dilations = dilations,
    };
    // rechannel (1) + two causal layers (6 each: conv k0, conv k1, bias, mixin,
    // 1x1, 1x1 bias) + head (1) + scale (1). Non-zero so the streamed output
    // depends on every tap of both dilations.
    std::array<float, 15> weights{0.9f, 0.6f, -0.4f,  0.05f, 0.3f,  0.7f, -0.02f, -0.5f,
                                  0.8f, 0.1f, -0.25f, 0.4f,  0.03f, 1.1f, 1.0f};

    WavenetProgramSpec spec() const noexcept {
        return {.block_size = 2,
                .head_scale = 1.0f,
                .stream_instances = 1,
                .arrays = {&layer, 1},
                .weights = weights};
    }
};

// Independent double-precision reference for the fixture over a whole stream,
// with zero state before the first sample.
std::vector<double> reference(const Fixture& f, const std::vector<float>& x) {
    const auto& w = f.weights;
    const std::size_t T = x.size();
    std::vector<double> act(T), head(T, 0.0), out(T);
    for (std::size_t t = 0; t < T; ++t)
        act[t] = static_cast<double>(w[0]) * x[t];
    std::size_t off = 1;
    for (const auto dilation : f.dilations) {
        std::vector<double> next(T);
        for (std::size_t t = 0; t < T; ++t) {
            const double back = t >= dilation ? act[t - dilation] : 0.0;
            const double z = static_cast<double>(w[off + 2]) + w[off] * back + w[off + 1] * act[t] +
                             static_cast<double>(w[off + 3]) * x[t];
            const double a = std::tanh(z);
            head[t] += a;
            next[t] = act[t] + w[off + 5] + w[off + 4] * a;
        }
        act.swap(next);
        off += 6;
    }
    for (std::size_t t = 0; t < T; ++t)
        out[t] = static_cast<double>(w[off]) * head[t] * w.back();
    return out;
}

bool wait_for_completion(SharedIoComputePlan& plan,
                         std::optional<SharedIoComputePlan::Completion>& completion) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!completion && std::chrono::steady_clock::now() < deadline) {
        plan.drain(std::numeric_limits<std::uint64_t>::max());
        completion = plan.pop_completion();
        if (!completion)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return completion.has_value();
}

} // namespace

int main() {
    const auto fail = [](std::string_view stage) {
        std::cerr << "mixed_dilation_history_proof status=failed stage=" << stage << '\n';
        return 1;
    };
    Fixture fixture;
    if (!validate_wavenet_spec(fixture.spec()).accepted())
        return fail("fixture_validation");

    pulp::test::DawnTransferCallCounter transfer_counter(
        pulp::test::DawnTransferCallCounter::InstallMode::DeferredSingleInstall);
    // Dawn retains the installed table for the lifetime of this process.
    static DawnProcTable procs = *transfer_counter.deferred_proc_table();
    procs.queueOnSubmittedWorkDone = &on_submitted_work_done;
    procs.devicePopErrorScope = &pop_error_scope;
    auto created = DawnSharedIoProvider::create(
        {.expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
         .proc_table_override_for_testing = &procs,
         .storage_kind = SharedIoArenaProvider::StorageKind::ImportedHostPointer});
    if (!created.provider)
        return 77;
    auto& provider = *created.provider;

    auto program = DawnSharedIoWavenetProgram::create(provider, fixture.spec());
    if (!program)
        return fail("program_create");
    // The plan owns the program; keep a handle for the history-reset checks.
    auto* const wavenet = program.get();

    SharedIoComputePlan plan;
    if (!plan.prepare(provider,
                      {.slots = 2,
                       .input_bytes_per_slot = 2u * sizeof(float),
                       .output_bytes_per_slot = 2u * sizeof(float),
                       .storage_kind = SharedIoArenaProvider::StorageKind::ImportedHostPointer},
                      std::move(program)))
        return fail("plan_prepare");

    // Preparation zeroes one ring per activation, sized from that layer's own
    // causal pad. Each target-size bucket is fully accounted for:
    //   8 bytes:  final activation ring
    //   16 bytes: dilation-1 ring + scale uniform + device stream state
    //   32 bytes: dilation-4 ring + rechannel uniform + head uniform
    //   64 bytes: the two layer uniforms
    const auto prepared = transfer_counter.snapshot();
    const bool exact_allocations = prepared.queue_write_buffer_target_size_histogram[8] == 1 &&
                                   prepared.queue_write_buffer_target_size_histogram[16] == 3 &&
                                   prepared.queue_write_buffer_target_size_histogram[32] == 3 &&
                                   prepared.queue_write_buffer_target_size_histogram[64] == 2 &&
                                   prepared.queue_write_buffer_target_size_histogram[4] == 0 &&
                                   prepared.queue_write_buffer_target_size_histogram[12] == 0;
    if (!exact_allocations) {
        std::cerr << "mixed_dilation_history_proof status=failed stage=allocations"
                  << " queue_writes=" << prepared.queue_write_buffer_calls
                  << " bytes=" << prepared.queue_write_buffer_bytes
                  << " target8=" << prepared.queue_write_buffer_target_size_histogram[8]
                  << " target16=" << prepared.queue_write_buffer_target_size_histogram[16]
                  << " target32=" << prepared.queue_write_buffer_target_size_histogram[32]
                  << " target64=" << prepared.queue_write_buffer_target_size_histogram[64] << '\n';
        return 1;
    }

    // Stream 12 two-sample blocks through two slots: the dilation-4 taps reach
    // two blocks back and every ring wraps several times. Each block must match
    // the reference computed over the whole stream.
    transfer_counter.reset();
    constexpr std::uint64_t blocks = 12;
    std::vector<float> stream(blocks * 2u), streamed(blocks * 2u, -9.0f);
    for (std::size_t i = 0; i < stream.size(); ++i)
        stream[i] = 0.7f * std::sin(0.9f * static_cast<float>(i)) - 0.1f;
    std::uint64_t sequence = 1;
    const auto run_stream = [&](std::vector<float>& out) -> const char* {
        for (std::uint64_t block = 0; block < blocks; ++block, ++sequence) {
            auto write = plan.acquire_input(sequence, 0);
            if (!write || write->bytes.size() != 2u * sizeof(float))
                return "input_lease";
            auto* input = reinterpret_cast<float*>(write->bytes.data());
            input[0] = stream[block * 2u];
            input[1] = stream[block * 2u + 1u];
            if (!plan.submit({write->token, 0}))
                return "submit";
            std::optional<SharedIoComputePlan::Completion> completion;
            if (!wait_for_completion(plan, completion))
                return "completion";
            auto output = plan.acquire_output(*completion);
            if (!output || output->bytes.size() != 2u * sizeof(float))
                return "output";
            const auto* result = reinterpret_cast<const float*>(output->bytes.data());
            out[block * 2u] = result[0];
            out[block * 2u + 1u] = result[1];
            if (!plan.release_output({output->token}))
                return "output_release";
        }
        return nullptr;
    };
    if (const char* stage = run_stream(streamed))
        return fail(stage);
    const auto expected = reference(fixture, stream);
    double worst = 0.0;
    for (std::size_t i = 0; i < stream.size(); ++i)
        worst = std::max(worst, std::abs(static_cast<double>(streamed[i]) - expected[i]));
    if (!(worst < 1e-5)) {
        std::cerr << "mixed_dilation_history_proof status=failed stage=stream_parity worst="
                  << worst << '\n';
        return 1;
    }

    // Submissions read and extend the rings in place and advance the stream
    // position on the device: no buffer copies and no host writes.
    const auto submitted = transfer_counter.snapshot();
    const bool zero_transfers = submitted.copy_buffer_to_buffer_calls == 0 &&
                                submitted.copy_buffer_to_buffer_bytes == 0 &&
                                submitted.queue_write_buffer_calls == 0;
    if (!zero_transfers) {
        std::cerr << "mixed_dilation_history_proof status=failed stage=transfers"
                  << " copies=" << submitted.copy_buffer_to_buffer_calls
                  << " copy_bytes=" << submitted.copy_buffer_to_buffer_bytes
                  << " writes=" << submitted.queue_write_buffer_calls << '\n';
        return 1;
    }

    // The device position advanced by one block per executed block.
    std::uint32_t position = 0;
    if (!wavenet->read_stream_position(position) || position != blocks * 2u)
        return fail("position_after_stream");

    // Warm reuse opens a new sequence without writing or clearing GPU state.
    transfer_counter.reset();
    if (!plan.reprime_when_quiescent(SharedIoHistoryPolicy::KeepForPool))
        return fail("pool_recycle");
    const auto recycled = transfer_counter.snapshot();
    if (recycled.queue_write_buffer_calls || recycled.copy_buffer_to_buffer_calls)
        return fail("pool_transfer");
    if (!wavenet->read_stream_position(position) || position != blocks * 2u)
        return fail("pool_position");
    sequence = 1;
    std::vector<float> warm(stream.size(), -9.0f);
    if (const char* stage = run_stream(warm))
        return fail(stage);
    auto doubled = stream;
    doubled.insert(doubled.end(), stream.begin(), stream.end());
    const auto continuous = reference(fixture, doubled);
    for (std::size_t i = 0; i < stream.size(); ++i)
        if (!(std::abs(static_cast<double>(warm[i]) - continuous[i + stream.size()]) < 1e-5))
            return fail("pool_history");

    // A fresh epoch must clear the device rings and restart stream admission.
    const auto old_epoch = plan.preparation_epoch();
    if (!plan.reprime_when_quiescent() || plan.preparation_epoch() == old_epoch)
        return fail("epoch_reprime");
    if (!wavenet->read_stream_position(position) || position != 0)
        return fail("epoch_position");
    sequence = 1;
    std::vector<float> after_epoch(stream.size(), -9.0f);
    if (const char* stage = run_stream(after_epoch))
        return fail(stage);
    if (std::memcmp(after_epoch.data(), streamed.data(), streamed.size() * sizeof(float)) != 0)
        return fail("epoch_history");

    // A history reset (host reset or transport jump) zeroes every ring, so the
    // same input streamed again must reproduce the first run bit for bit.
    std::vector<float> after_reset(stream.size(), -9.0f);
    if (!wavenet->reset_history(0))
        return fail("reset_history");
    if (const char* stage = run_stream(after_reset))
        return fail(stage);
    // Seeding the position three blocks short of the u32 wrap makes the stream
    // position wrap mid-stream; power-of-two rings keep every column index
    // exact across the wrap, so the output is again bit-identical.
    std::vector<float> across_wrap(stream.size(), -9.0f);
    constexpr std::uint32_t near_wrap = std::numeric_limits<std::uint32_t>::max() - 3u * 2u + 1u;
    if (!wavenet->reset_history(near_wrap))
        return fail("reset_history_near_wrap");
    // The seed must actually reach the device, or the wrap below is never
    // exercised; afterwards the position must have wrapped past 2^32.
    if (!wavenet->read_stream_position(position) || position != near_wrap)
        return fail("position_seed");
    if (const char* stage = run_stream(across_wrap))
        return fail(stage);
    if (!wavenet->read_stream_position(position) ||
        position != static_cast<std::uint32_t>(near_wrap + blocks * 2u))
        return fail("position_wrap");
    if (std::memcmp(after_reset.data(), streamed.data(), streamed.size() * sizeof(float)) != 0)
        return fail("reset_mismatch");
    if (std::memcmp(across_wrap.data(), streamed.data(), streamed.size() * sizeof(float)) != 0)
        return fail("position_wrap_mismatch");

    // No readback or later audio submission can supply a missing reset fence.
    const auto resets = provider.stats().wavenet_resets_completed;
    if (!wavenet->reset_history(33))
        return fail("reset_before_release");
    if (provider.stats().wavenet_resets_completed != resets + 1)
        return fail("reset_queue_completion");
    if (!plan.release() || !provider.drain())
        return fail("release");

    for (const auto& [outcome, name] :
         {std::pair{WGPUQueueWorkDoneStatus_Error, "error"},
          std::pair{WGPUQueueWorkDoneStatus_CallbackCancelled, "cancelled"},
          std::pair{WGPUQueueWorkDoneStatus_Success, "late_success"}}) {
        const bool hold = outcome == WGPUQueueWorkDoneStatus_Success;
        const auto fail_reset = [&](std::string_view stage) {
            std::cerr << "reset_case=" << name << ' ';
            return fail(stage);
        };
        ResetCompletion reset{outcome}; // Outlive the plan and its provider.
        auto failed = DawnSharedIoProvider::create(
            {.expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
             .proc_table_override_for_testing = &procs});
        if (!failed.provider)
            return fail_reset("reset_failure_provider");
        auto& faulted = *failed.provider;
        auto failed_program = DawnSharedIoWavenetProgram::create(faulted, fixture.spec());
        auto* const failed_wavenet = failed_program.get();
        SharedIoComputePlan failed_plan;
        if (!failed_wavenet ||
            !failed_plan.prepare(
                faulted,
                {.slots = 2,
                 .input_bytes_per_slot = 2u * sizeof(float),
                 .output_bytes_per_slot = 2u * sizeof(float),
                 .storage_kind = SharedIoArenaProvider::StorageKind::ImportedHostPointer},
                std::move(failed_program)))
            return fail_reset("reset_failure_prepare");

        constexpr auto budget = std::chrono::milliseconds(100);
        if (hold)
            faulted.set_drain_budget_ns(std::chrono::nanoseconds(budget).count());
        next_reset = &reset;
        const auto start = std::chrono::steady_clock::now();
        const auto initial_epoch = failed_plan.preparation_epoch();
        const bool succeeded = failed_plan.reprime_when_quiescent();
        const auto elapsed = std::chrono::steady_clock::now() - start;
        next_reset = nullptr;
        const bool rejected = !succeeded && failed_plan.preparation_epoch() == initial_epoch &&
                              !failed_plan.acquire_input(0, 0) &&
                              faulted.stats().wavenet_resets_completed == 0 &&
                              !faulted.can_resume_after_drain();

        // A busy device can finish after the short reset deadline. Collect its
        // real result before a failed drain destroys the device.
        while (hold && !reset.received &&
               std::chrono::steady_clock::now() < start + std::chrono::seconds(5)) {
            faulted.poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (reset.received != WGPUQueueWorkDoneStatus_Success)
            return fail_reset("reset_native_completion");
        if (hold) {
            // Program release checks the pending guard directly. Plan release
            // first drains, which must also refuse while the callback is held.
            const bool pinned = !failed_wavenet->release() && !faulted.drain() &&
                                !failed_plan.release() && faulted.stats().slots_destroyed == 0;
            // The native message was borrowed for the duration of the callback.
            reset.deliver(*reset.received, {});
            faulted.set_drain_budget_ns(0);
            if (!pinned || elapsed < budget || elapsed >= std::chrono::seconds(5))
                return fail_reset("reset_timeout_retirement");
        }
        if (!rejected)
            return fail_reset("reset_failure_accepted");

        // Even late success only permits retirement. It cannot authorize
        // another submission or retroactively create a successful reset.
        if (reset.original.callback || !faulted.drain() || faulted.can_resume_after_drain() ||
            failed_plan.reprime_when_quiescent() ||
            failed_plan.preparation_epoch() != initial_epoch || failed_plan.acquire_input(0, 0) ||
            failed_wavenet->reset_history(0) || failed_wavenet->read_stream_position(position) ||
            faulted.stats().wavenet_resets_completed != 0 || !failed_plan.release())
            return fail_reset("reset_failure_retirement");
    }

    // Three withheld scopes must share a single reset budget. Each callback
    // outlives the wait and can retire safely after the plan is released.
    {
        DelayedScopes scopes;
        auto failed = DawnSharedIoProvider::create(
            {.expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
             .proc_table_override_for_testing = &procs});
        if (!failed.provider)
            return fail("error_scope_timeout_provider");
        auto& faulted = *failed.provider;
        auto failed_program = DawnSharedIoWavenetProgram::create(faulted, fixture.spec());
        if (!failed_program)
            return fail("error_scope_timeout_program");
        auto* const failed_wavenet = failed_program.get();
        SharedIoComputePlan failed_plan;
        if (!failed_plan.prepare(
                faulted,
                {.slots = 2,
                 .input_bytes_per_slot = 2u * sizeof(float),
                 .output_bytes_per_slot = 2u * sizeof(float),
                 .storage_kind = SharedIoArenaProvider::StorageKind::ImportedHostPointer},
                std::move(failed_program)))
            return fail("error_scope_timeout_prepare");
        constexpr auto budget = std::chrono::milliseconds(100);
        faulted.set_drain_budget_ns(std::chrono::nanoseconds(budget).count());
        delayed_scopes = &scopes;
        const auto start = std::chrono::steady_clock::now();
        const bool succeeded = failed_wavenet->reset_history(33);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        delayed_scopes = nullptr;
        faulted.set_drain_budget_ns(0);
        while (!scopes.ready() &&
               std::chrono::steady_clock::now() < start + std::chrono::seconds(5)) {
            faulted.poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!scopes.ready())
            return fail("error_scope_native_completion");
        if (succeeded || elapsed < budget || elapsed >= budget * 3 ||
            faulted.can_resume_after_drain() || faulted.stats().wavenet_resets_completed != 0)
            return fail("error_scope_timeout_bound");
        if (!failed_plan.release())
            return fail("error_scope_retirement");
        for (auto& completion : scopes.callbacks)
            completion.deliver();
        if (faulted.can_resume_after_drain() || faulted.stats().wavenet_resets_completed != 0)
            return fail("error_scope_late_success");
    }

    std::cout << "mixed_dilation_history_proof"
              << " ring_bytes=[16,32,8]"
              << " copies=0 blocks=" << blocks << " worst=" << worst
              << " warm=continuous epoch=bit_exact reset=bit_exact position_wrap=bit_exact "
                 "reset_release=complete status=passed\n";
    return 0;
}
