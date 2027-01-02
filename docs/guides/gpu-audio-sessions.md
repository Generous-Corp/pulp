# Investigate GPU audio after playback

Build the preview SDK with `-DPULP_GPU_AUDIO_SESSIONS=ON` and link `Pulp::gpu-audio`.
Guard the member and calls with `#if PULP_GPU_AUDIO_SESSIONS`. Default builds omit the API and writer.

Include `<pulp/gpu_audio/gpu_audio_transport.hpp>`. Declare a `GpuAudioSession session` after the transport.
On the control thread after prepare, supply the model's 32-byte SHA-256 digest and requested engine.

```cpp
using namespace pulp::gpu_audio;
session.start(transport, {plugin, version, format, host, host_version, channels,
                          GpuAudioProgramKind::Neural, digest, GpuAudioEngine::Gpu});
```

For A2, use `GpuAudioProgramKind::NeuralA2` and append `node.a2_status()`.
Call `session.stop()` before release or another prepare. Destruction joins the writer.

Use public ASCII labels up to 64 characters and `unknown` for missing host details.
Never supply credentials, personal data or filenames. Only metadata and counters stay on disk.
No audio, project state or parameters are saved. Nothing is uploaded.

macOS uses `~/Library/Logs/PulpGPU/<plugin>`. Linux uses the platform logs directory.
Directory names use lowercase ASCII. Records preserve the original spelling.
The writer skips files with extra permissions or macOS access lists.
Eight writers per plug-in can each keep two 256 KiB files. Busy slots or storage errors can leave gaps.

Run `pulp gpu sessions` over SSH as the same user. Add `--json` for up to 500 observations, newest first.
Match session ID and model digest. Check recovery and refusal reasons alongside cumulative fallback counts.
The writer samples every 100 ms and logs observed changes and fault onsets, then moving counters every ten seconds.
Brief changes and timing peaks can escape sampling. Running engine is an estimate. Device details are unavailable.

Compare `lead_blocks` and `lead_samples` across sessions. Zero means no declared lead.
The four `arrival_*` counts show late results and those with zero, one or at least two whole blocks
before the due callback. Provider and node deadline rejections count as late. Dropped inputs retain their place in time and add no result. A callback miss can occur separately.
