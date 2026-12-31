#pragma once

// Connects the A2 calibration run to the real session. It never falls back: no
// GPU, staged memory or a failed session ends the run.

#include "a2_calibration_fixture.hpp"
#include "a2_calibration_run.hpp"

#include <pulp/gpu_audio/gpu_a2.hpp>

#include <memory>
#include <string>

namespace pulp::test::a2 {

// The product's lead. No more blocks than that ever wait for the GPU, because a
// callback takes its result before it submits the next block.
inline constexpr std::uint32_t kLead = 3, kSlots = kLead;

struct SessionEngineResult {
    std::unique_ptr<Engine> engine; // null when refused
    std::string refusal;
};
// The session has run the node's warm-up blocks, so sequence zero is the first
// live block. ExpectedOutput has run the same silence.
SessionEngineResult make_session_engine(gpu_audio::GpuA2Kind kind, const ModelFixture& model);

// The CPU model's output for one stream, computed before the run. One Full
// block takes about 0.7 ms, so four streams would fill a whole callback.
class ExpectedOutput {
  public:
    ExpectedOutput(const ModelFixture& model, std::uint64_t stream, std::uint64_t quanta);
    // Starts again at the first quantum. It must not outlive this object.
    std::unique_ptr<Reference> replay() const;

  private:
    std::vector<float> first_inputs_; // one sample per quantum
    std::vector<float> output_;
};

} // namespace pulp::test::a2
