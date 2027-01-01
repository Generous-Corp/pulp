# Investigate GPU audio after playback

Include `<pulp/gpu_audio/gpu_audio_session.hpp>` and link `Pulp::gpu-audio`.
Declare a `GpuAudioSession session` member after the transport. On the control
thread, after preparing the transport, start recording with the model's
32-byte SHA-256 digest and the engine you requested.

```cpp
using namespace pulp::gpu_audio;
session.start(transport, {plugin, version, format, host, host_version, channels,
                          GpuAudioProgramKind::Neural, digest, GpuAudioEngine::Gpu});
```

For A2, pass `GpuAudioProgramKind::NeuralA2` and append `node.a2_status()`
to the initializer. Call `session.stop()` before release or another prepare.
Destruction waits for the writer. Leave the session running across suspension.

Use public display labels of up to 64 ASCII characters. Use `unknown` for
missing host details. Never supply credentials, user data or filenames.
Only metadata and counters stay on disk. No samples, project state or
parameter values are saved. Nothing is uploaded.

On macOS, look in `~/Library/Logs/PulpGPU/<plugin>`. Linux uses the platform
logs directory. Eight writers per plug-in can each keep two 256 KiB files.
Storage errors or a busy set of slots can leave gaps. A successful start
means the worker launched. Verify the first record before relying on it.

Run `pulp gpu sessions` over SSH as the same user. Add `--json` for up to
500 observations, newest first. Match the session ID and model digest.
Compare cumulative counts around the reported time. A rejected late result
and a callback miss can occur separately. Check recovery and unavailability
before attributing a fallback to a provider failure. Running engine is an
estimate. Worker timing peaks cover sampled intervals only.

The writer checks every 100 ms. It logs observed transitions and fault
onsets, then updates moving counters about every ten seconds. Times mark
observations. Brief changes between reads can be missed.
