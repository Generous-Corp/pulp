# Test without a DAW

Most plugin bugs can be caught without opening a DAW. Pulp runs a processor in
a headless host, renders built plugins offline, and runs the format validators
from the command line. All of it works the same in CI and for coding agents.

## Run the tests

```bash
pulp test
```

`pulp test` builds if needed and runs the project's tests through CTest. A new
project's `tests/` already has four. They check that audio comes out, that
the output meter publishes only when it changes, the plugin's descriptor, and
that saved state loads back.

## Run a processor headlessly

`HeadlessHost` wraps a processor the way a format adapter does, with no audio
device and no window. It prepares the processor, runs blocks through it, and
exposes its parameters and saved state.

```cpp
#include <catch2/catch_test_macros.hpp>
#include <pulp/format/headless.hpp>
#include <pulp/format/validation_assertions.hpp>
#include "my_plugin.hpp"

namespace v = pulp::format::validation;

TEST_CASE("Output is finite and state round-trips") {
    pulp::format::HeadlessHost host(my_plugin::create_my_plugin);
    host.prepare(48000, 512);
    host.state().set_value(my_plugin::kMix, 50.0f);

    pulp::audio::Buffer<float> in(2, 512), out(2, 512);
    for (std::size_t i = 0; i < 512; ++i)
        in.channel(0)[i] = in.channel(1)[i] = 0.5f;
    const float* in_ptrs[] = {in.channel(0).data(), in.channel(1).data()};
    pulp::audio::BufferView<const float> iv(in_ptrs, 2, 512);
    auto ov = out.view();
    host.process(ov, iv);

    REQUIRE(v::check_finite(ov));
    REQUIRE(v::check_state_round_trip(host));
}
```

`validation_assertions.hpp` has the checks most plugins need: finite output,
silence, signal present, peak below a limit, parameter and state round trips,
and MIDI and SysEx equality. Each returns a result with a message that says
what failed. `HeadlessHost::render_offline()` renders a whole audio file
through the processor.

Good first tests for any plugin:

- Output stays finite for silence, a full-scale sine and white noise.
- Saved state loads back to the same parameter values.
- The plugin behaves the same at several sample rates and block sizes,
  including odd block sizes such as 1 and 33.

## Validate the built formats

```bash
pulp validate
```

This runs `auval` on Audio Units, and pluginval on VST3 and clap-validator on
CLAP when they are installed. `pulp validate --report out.json` writes a JSON
report for CI.

## Render a built plugin offline

`pulp audio render` loads a built bundle, feeds it a signal or a WAV file, and
writes the output as a WAV. No audio device is involved:

```bash
pulp audio render --plugin path/to/MyPlugin.clap --out /tmp/out.wav \
  --duration-ms 2000 --input-signal sine:440,-12 --param 2=12
```

`--param` sets a parameter by ID, optionally at a given frame, and `--midi`
sends notes to an instrument. `--json` prints level and peak metrics for the
render.

Render the same stimulus through two builds and compare the files to check that
a change did what you meant. The optional
[Audio Quality Lab](audio-quality-lab.md) compares renders along one axis at a
time, such as tonal balance or added high-frequency content.

## Measure the audio

Pulp's measurement library covers seeded test signals, THD and THD+N,
frequency response, and least-squares tone fitting that can check aliasing
below -100 dB. [Measurement harnesses](measurement-harnesses.md) shows how to
use them in ordinary tests and how to state what each one cannot detect.

## Next

- [Testing](testing.md): test layers, editor screenshots, golden files and
  validators in more depth
- [Tracing](tracing.md): find out where time goes with Perfetto
</content>
</invoke>
