# Windows and Linux CLAP editor A/B

Use the same Pulp revision, release configuration and PulpGain CLAP product in two build
directories. Enable `PULP_BUILD_EXAMPLES` and `PULP_BUILD_EDITOR_AB_NONMAC`. Set
`PULP_UI_FROM_VELLUM_IN_TREE=OFF` for A and `ON` for B. B needs a Vellum SDK for
the exact platform and the Vellum audio and graph integration options. Use the
same native architecture and render configuration for both. Build `PulpGain_CLAP`
in each directory and `pulp-editor-ab-nonmac-probe` once. The probe links the
CLAP headers and OS APIs.

Use an isolated Windows desktop session or Linux Xvfb display. The host embeds
the editor through CLAP and needs no DAW or audio device. Keep the top-left
rectangle clear, use a fixed 1x display scale, and provide a display large enough
for the editor. Clear editor-disable and headless environment flags for this
windowed run. On Linux, prefix the command with `xvfb-run -a` when using Xvfb.

```sh
python3 tools/editor-open/nonmac/editor_ab_nonmac.py \
  --probe /path/to/pulp-editor-ab-nonmac-probe \
  --a /path/to/pulp-build/PulpGain.clap --b /path/to/vellum-build/PulpGain.clap \
  --host-class hosted --path-observer /path/to/local-render-observer \
  --out /path/to/new-evidence-directory
```

The probe starts a fresh process for each sample. Open time runs from CLAP GUI
creation to the first sampled nonuniform frame on the embedded editor, including
native host setup. For steady updates it alternates the input gain via CLAP and
waits for the pixel pattern of each setting. It records 32 intervals after four
warmup updates, with a 16 ms minimum interval between observations. The metric
is the median observed update interval for this workload. Its clock includes
message pumping, pixel readback and polling. RSS is the live process resident
working set after the update workload, with the editor still open.

Each block interleaves A, B, a second fresh A, and B with a known defect. Order
rotates across blocks. The defect inserts 8 ms before GUI creation and adds 8 ms
to each steady update interval. It also touches and retains 16 MiB of ballast
immediately before the RSS sample. These are probe-only controls. The judge uses
the greater of paired A/A median bias and IQR as the noise floor. The planted
defect must exceed the floor and reach its nominal size within that floor.
The candidate regression thresholds are 8 ms, 8 ms and 16 MiB, with agreement
in nine of ten quiet blocks. The five-block smoke requires agreement in all
five. For hosted flip evidence, repeat the ten-block run on three distinct
runner instances. Record every run. These thresholds bound what the comparison
can detect on the tested host.

Hosted runs use a fixed-work calibration before and after each block and discard
blocks with a change above 5%. Linux also discards blocks with steal at or above
2%. More than 30% discarded leaves the run unmeasured. On UTM or Proxmox pass
`--quiet-check` with an executable that emits JSON before and after each block.
UTM requires `quiet: true`, `running_vms: 1`, three `host_idle_percent` readings
of at least 80, and `guest_idle_percent` of at least 90. Proxmox requires
`quiet: true` plus `exclusive_vm: true` or `pinned_cores: true`.

## Renderer evidence

Provide a host-appropriate observer to classify the actual render path across
each sample. The runner sets `PULP_TRACE_PATH` per probe process. After the probe
exits, the observer receives the trace path, probe PID, binary SHA-256 and
absolute CLAP binary path as separate arguments. It returns a JSON object with
`pid`, `binary_sha256`, `ui_provider` (`pulp` or `vellum`), `render_path`,
`backend`, `adapter_class`, `adapter_name` and an `evidence` string naming the
observed paint and provider evidence. CPU raster reports `render_path: cpu-raster`
and uses `none` for both adapter fields. Software GPU reports `render_path: gpu`
and `adapter_class: software`, with the actual adapter name. A trace with missing,
ambiguous or mixed paths must produce no receipt. Use `PULP_TRACING=ON` in both development builds and keep the original captures.
Timing and RSS include the instrumentation overhead for that build configuration. Renderer observer implementations
depend on the host and the available provider trace events.

A run without an observer can collect raw observations. It returns UNMEASURED
until the per-process renderer and UI provider are identified. An A/B with
different render paths also returns UNMEASURED. The runner retains all samples,
quiet receipts and per-metric verdicts in `verdict.json` and writes outstanding
rows to `unmeasured.json`. Exit 0 means all three metrics passed for the observed
software path. Exit 1 means at least one measured regression. Exit 2 means
collection or sensitivity evidence is incomplete.

See [the unmeasured ledger](unmeasured.md) for the platform claims that need
additional evidence.
