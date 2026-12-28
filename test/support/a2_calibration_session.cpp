#include "a2_calibration_session.hpp"

#include "detail/a2_cpu_reference.hpp"
#include "detail/a2_streaming_backend.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string>

namespace pulp::test::a2 {
namespace {

using gpu_audio::GpuA2BlockStatus;
using gpu_audio::GpuA2Session;
using gpu_audio::detail::kA2WarmUpBlocks;
using Access = gpu_audio::detail::GpuA2SessionAccess;

class SessionEngine final : public Engine {
  public:
    SessionEngine(GpuA2Session::Config config, std::unique_ptr<GpuA2Session> session)
        : config_(config), session_(std::move(session)) {}

    EngineFacts facts() const override {
        // A lost device or failed session has no identity, so its facts differ
        // from the ones at the start and the run fails.
        const auto identity = Access::provider_identity(*session_);
        if (!identity || !Access::identity_current(*session_, *identity))
            return {};
        return {.target = gpu_audio::detail::a2_running_target(config_, &*identity),
                .registry_id = std::to_string(identity->provider.native_runtime_registry_id),
                .real_gpu = true,
                .imported_memory = identity->imported_memory};
    }
    // The node runs the same silence before its first live block.
    bool warm_up() {
        const std::vector<float> silence(kQuantumFrames);
        std::vector<float> output(kQuantumFrames);
        SteadyClock clock;
        const auto give_up = clock.now_ns() + 10'000'000'000;
        for (std::uint32_t block = 0; block < kA2WarmUpBlocks; ++block) {
            if (!session_->submit_block(silence, block, gpu_audio::GpuA2Session::kNoDeadline))
                return false;
            std::optional<Delivery> delivery;
            while (!(delivery = receive_raw(output))) {
                if (clock.now_ns() > give_up)
                    return false;
                service(clock.now_ns());
                clock.pause();
            }
            if (!delivery->succeeded)
                return false;
        }
        return true;
    }
    bool submit(std::span<const float> input, std::uint64_t sequence,
                std::uint64_t deadline_ns) override {
        return session_->submit_block(input, sequence + kA2WarmUpBlocks, deadline_ns);
    }
    void service(std::uint64_t now_ns) override {
        (void)session_->service(now_ns);
    }
    std::optional<Delivery> receive(std::span<float> output) override {
        auto delivery = receive_raw(output);
        if (delivery)
            delivery->sequence -= kA2WarmUpBlocks;
        return delivery;
    }

  private:
    std::optional<Delivery> receive_raw(std::span<float> output) {
        const auto result = session_->receive(output);
        if (!result)
            return std::nullopt;
        return Delivery{result->sequence, result->status == GpuA2BlockStatus::GpuDelivered};
    }

    GpuA2Session::Config config_; // borrows the fixture's weights
    std::unique_ptr<GpuA2Session> session_;
};

class Replay final : public Reference {
  public:
    Replay(std::span<const float> first_inputs, std::span<const float> output)
        : first_inputs_(first_inputs), output_(output) {}
    void process(std::span<const float> input, std::span<float> output) override {
        // Past the end, or for other input, nothing is correct.
        if (next_ >= first_inputs_.size() || input.front() != first_inputs_[next_]) {
            std::ranges::fill(output, std::numeric_limits<float>::quiet_NaN());
            return;
        }
        std::ranges::copy(output_.subspan(next_++ * kQuantumFrames, kQuantumFrames),
                          output.begin());
    }

  private:
    std::span<const float> first_inputs_, output_;
    std::size_t next_ = 0;
};

} // namespace

SessionEngineResult make_session_engine(gpu_audio::GpuA2Kind kind, const ModelFixture& model) {
    const GpuA2Session::Config config{.kind = kind,
                                      .sample_rate = kModelRate,
                                      .block_size = kQuantumFrames,
                                      .weights = model.weights(),
                                      .slots = kSlots};
    auto created = GpuA2Session::create(config);
    if (!created)
        return {.refusal = "the A2 GPU session did not start"};
    auto engine = std::make_unique<SessionEngine>(config, std::move(created.session));
    const auto facts = engine->facts();
    if (!facts.real_gpu)
        return {.refusal = "the GPU could not be identified"};
    if (!facts.imported_memory)
        return {.refusal = "staged memory"};
    if (!engine->warm_up())
        return {.refusal = "the GPU did not finish the warm-up blocks"};
    return {.engine = std::move(engine)};
}

ExpectedOutput::ExpectedOutput(const ModelFixture& model, std::uint64_t stream,
                               std::uint64_t quanta)
    : first_inputs_(static_cast<std::size_t>(quanta)),
      output_(static_cast<std::size_t>(quanta) * kQuantumFrames) {
    gpu_audio::detail::A2CpuReference reference(model.spec(kQuantumFrames));
    StreamInput source(stream);
    std::vector<float> input(kQuantumFrames);
    for (std::uint32_t block = 0; block < kA2WarmUpBlocks; ++block)
        if (std::vector<float> ignored(kQuantumFrames); !reference.process(input, ignored))
            throw std::runtime_error("the CPU model refused a block");
    for (std::size_t q = 0; q < first_inputs_.size(); ++q) {
        source.fill(input);
        first_inputs_[q] = input.front();
        if (!reference.process(input,
                               std::span(output_).subspan(q * kQuantumFrames, kQuantumFrames)))
            throw std::runtime_error("the CPU model refused a block");
    }
}

std::unique_ptr<Reference> ExpectedOutput::replay() const {
    return std::make_unique<Replay>(first_inputs_, output_);
}

} // namespace pulp::test::a2
