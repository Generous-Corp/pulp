# Vellum unit 7 design-import cutover

Status: inventory and first packet, 2026-12-21. This plan keeps Pulp's importer
sources in place while the installed Vellum importer becomes the command path.
The inventory is grouped by edge kind so each packet has a bounded review surface.

## Replacement contract

`pulp import-design --project <project> ...` delegates to the installed `vellum
import ...` command. `PULP_VELLUM_CLI` and the pinned SDK copy are searched before
PATH fallback. If no Vellum CLI exists, Pulp exits 2 and prints the pinned
`install.sh --version` command. The legacy `pulp-import-design` binary remains
available for existing file imports until the later removal packet.

| Edge kind | Pulp edge inventory | Vellum replacement | Vellum move required first |
| --- | --- | --- | --- |
| CLI | `tools/cli/pulp_cli.cpp`, `tools/cli/cli_delegate.cpp`, `tools/cli/import_design_moved.*`, `tools/cli/CMakeLists.txt`, `test/cli_vellum_forward_test.sh`, `test/test_cli_import_design_moved.cpp` | `vellum import`, installed SDK `vellum_cli.py`, capability/error contract | **No** for project forwarding and missing-provider handling. Vellum issues 917 (SDK executable) and 922 (capability report) are required before removing the legacy binary or probing capabilities. |
| Figma | `tools/figma-plugin/**`, `tools/import-design/fig/**`, `tools/import-design/fig_decode.mjs`, `tools/import-design/figma_rest_export.py`, `test/fixtures/imports/figma-plugin/**`, Figma entries in `test/test_design_import_*` | `vellum import figma`, `vellum import --source-type figma`, and the Vellum Figma plugin/DesignIR package | **Yes**. Move the plugin envelope and Figma producer parity under Vellum before changing the Pulp producer or fixture owner. |
| import-validation | `tools/import-validation/**`, `tools/import-design/browser_capture/**`, `tools/import-design/*oracle*`, `tools/import-design/*parity*`, `test/test_importer_*`, `test/test_import_design_*` | Vellum importer capability, browser capture, native-vs-browser fidelity and round-trip commands | **Yes**. Issues 918 (HTML to DesignIR), 919 (browser capture runtime), 920 (authored-frame fit), 921 (fidelity gate), and 647 (HTML capture coverage) must land before moving validation authority. |
| workflows | `.github/workflows/**` importer jobs, `tools/scripts/vellum_*`, `tools/ci/vellum_*`, `CMakeLists.txt`, `tools/import-design/CMakeLists.txt`, install and release staging in `tools/cmake/**` | Vellum SDK's importer package and its CI/release capability checks | **Yes**. Issue 917 supplies the installed executable. Issue 922 supplies a machine-readable capability result for workflow gating. Pulp issue 13493 remains the parked detector until those are present. |
| tests | `test/cli_vellum_forward_test.sh`, `test/test_cli_import_design_moved.cpp`, `test/test_import_design_*.cpp`, `test/test_importer_*.py`, `tools/figma-plugin/test/**`, `test/ctest_script_inputs/**` | Vellum importer tests and the installed-consumer smoke command | **Yes** for moved importer and browser tests. The CLI forwarding and missing-provider controls are packet 1 and have no unmet Vellum dependency. |
| docs | `.agents/skills/import-design/SKILL.md`, `.claude/commands/import-design.md`, `CLAUDE.md` import guidance, `tools/import-design/IMPORT_DESIGN_MODULE_MAP.md`, `DEPENDENCIES.md`, `NOTICE.md`, this plan | Vellum `import` documentation, capability report, and migration notes | **Partly**. Packet 1 records the command contract. Rewrite command examples after issues 918-922 establish the final Vellum syntax. Remove Pulp ownership language only after the corresponding code packet lands. |

The inventory covers the 354 unit-7 edges through the repository-owned paths
above and the generated ownership projection in `.github/vellum-ownership.json`.
Generated ownership records remain evidence, not a deletion list.

## Packet split and order

Each packet is limited to fewer than 1000 counted changed lines. A packet may
retain compatibility shims, but it must not delete the Pulp importer before the
next packet has an installed-consumer receipt.

1. **CLI bridge (this change, no unmet dependency).** Keep `pulp import-design`
   as the stable entry point for project imports. Delegate to `vellum import`,
   preserve exit status, and fail clearly when the installed SDK lacks Vellum.
   Add the shell positive path and missing-provider negative control. Do not
   delete `tools/import-design`.
2. **Installed importer contract.** After Vellum 917 and 922, consume the
   installed importer and capability report in Pulp packaging and workflows.
   Close Pulp 13493 with an installed-consumer receipt.
3. **HTML and browser validation.** After Vellum 918-921 and 647, move the
   import-validation command wrappers and browser/native fidelity gates. The
   host must run browser checks because this lane never launches a browser.
4. **Figma producers and fixtures.** After the Vellum Figma plugin and DesignIR
   moves, transfer `tools/figma-plugin`, `.fig` decoding, REST export adapters,
   and their tests and fixtures. Preserve schema compatibility receipts.
5. **Illustrator and RmlUi edges.** After Vellum 627 and 626, transfer the
   Illustrator conversion and RmlUi-dependent validation edges. Keep Pulp's
   compatibility command until installed-consumer evidence is recorded.
6. **Documentation and retirement.** Update skills, command docs, dependency
   and notice records. Only then remove the legacy importer target, old staging,
   and Pulp-owned validation code in separate reviewed deletions.

## Packet 1 verification

Non-browser test command:

```sh
ctest --test-dir <build> -R 'cli-vellum-forward|test-cli-import-design-moved'
```

Host browser check, to be run by the lead outside this lane:

```sh
pulp import-design --project <project> --from html --file <panel.html> --validate
```

Applied lane lessons: fail closed on a missing provider, use an explicit
negative control, keep the change bounded, and commit before handoff.

## Exact path inventory

The following tracked paths are the edge inventory used for packet assignment.

### Figma (71 paths)

- `test/fixtures/imports/figma-plugin/synthetic-knob.png`
- `tools/figma-plugin/.gitignore`
- `tools/figma-plugin/README.md`
- `tools/figma-plugin/docs/building-the-pulp-library.md`
- `tools/figma-plugin/docs/headless-extraction.md`
- `tools/figma-plugin/docs/testing-against-elysium.md`
- `tools/figma-plugin/library-manifest.json`
- `tools/figma-plugin/manifest.json`
- `tools/figma-plugin/package-lock.json`
- `tools/figma-plugin/package.json`
- `tools/figma-plugin/schema/figma-plugin-export-v1.json`
- `tools/figma-plugin/scripts/build.mjs`
- `tools/figma-plugin/scripts/gen-types.mjs`
- `tools/figma-plugin/scripts/headless-payload.mjs`
- `tools/figma-plugin/scripts/headless-payload.test.mjs`
- `tools/figma-plugin/scripts/run-headless.mjs`
- `tools/figma-plugin/scripts/test.mjs`
- `tools/figma-plugin/src/assets.ts`
- `tools/figma-plugin/src/code.ts`
- `tools/figma-plugin/src/code.tsconfig.json`
- `tools/figma-plugin/src/extract-model.ts`
- `tools/figma-plugin/src/extract-pure.ts`
- `tools/figma-plugin/src/extract.ts`
- `tools/figma-plugin/src/faithful-vector.ts`
- `tools/figma-plugin/src/forge-roundtrip.ts`
- `tools/figma-plugin/src/headless.ts`
- `tools/figma-plugin/src/headless.tsconfig.json`
- `tools/figma-plugin/src/library-registry.ts`
- `tools/figma-plugin/src/resolve-control.ts`
- `tools/figma-plugin/src/serialize.ts`
- `tools/figma-plugin/src/tokens.ts`
- `tools/figma-plugin/src/types-contract.ts`
- `tools/figma-plugin/src/types.generated.ts`
- `tools/figma-plugin/src/types.ts`
- `tools/figma-plugin/src/ui.html`
- `tools/figma-plugin/src/ui.ts`
- `tools/figma-plugin/src/ui.tsconfig.json`
- `tools/figma-plugin/src/user-fonts.ts`
- `tools/figma-plugin/test/audio-widget-name.test.ts`
- `tools/figma-plugin/test/blend.test.ts`
- `tools/figma-plugin/test/bound-variables.test.ts`
- `tools/figma-plugin/test/constraints.test.ts`
- `tools/figma-plugin/test/dev-metadata.test.ts`
- `tools/figma-plugin/test/effects.test.ts`
- `tools/figma-plugin/test/faithful-vector.test.ts`
- `tools/figma-plugin/test/forge-roundtrip.test.ts`
- `tools/figma-plugin/test/layout.test.ts`
- `tools/figma-plugin/test/library-registry.test.ts`
- `tools/figma-plugin/test/masks.test.ts`
- `tools/figma-plugin/test/node-dispatch.test.ts`
- `tools/figma-plugin/test/paints.test.ts`
- `tools/figma-plugin/test/primitive-geometry.test.ts`
- `tools/figma-plugin/test/resolve-control.test.ts`
- `tools/figma-plugin/test/serialize.test.ts`
- `tools/figma-plugin/test/shape-typing.test.ts`
- `tools/figma-plugin/test/strokes.test.ts`
- `tools/figma-plugin/test/text-runs.test.ts`
- `tools/figma-plugin/test/tokens.test.ts`
- `tools/figma-plugin/test/transform.test.ts`
- `tools/figma-plugin/tsconfig.json`
- `tools/import-design/fig/container.mjs`
- `tools/import-design/fig/fig.test.mjs`
- `tools/import-design/fig/fonts.mjs`
- `tools/import-design/fig/kiwi.mjs`
- `tools/import-design/fig/paths-layout-stroke.test.mjs`
- `tools/import-design/fig/paths.mjs`
- `tools/import-design/fig/paths.test.mjs`
- `tools/import-design/fig/scene.mjs`
- `tools/import-design/fig/testdata/make_synthetic_fig.mjs`
- `tools/import-design/fig_decode.mjs`
- `tools/import-design/figma_rest_export.py`

### import-validation (136 paths)

- `tools/import-design/browser_capture/README.md`
- `tools/import-design/browser_capture/browser_pipe.integration.test.mjs`
- `tools/import-design/browser_capture/browser_process.mjs`
- `tools/import-design/browser_capture/browser_process.test.mjs`
- `tools/import-design/browser_capture/capture.integration.test.mjs`
- `tools/import-design/browser_capture/capture.mjs`
- `tools/import-design/browser_capture/capture_frame_fitting.integration.test.mjs`
- `tools/import-design/browser_capture/capture_geometry.integration.test.mjs`
- `tools/import-design/browser_capture/capture_horizon.integration.test.mjs`
- `tools/import-design/browser_capture/capture_integration_support.mjs`
- `tools/import-design/browser_capture/capture_interaction_guards.integration.test.mjs`
- `tools/import-design/browser_capture/capture_interactions.integration.test.mjs`
- `tools/import-design/browser_capture/capture_paint.integration.test.mjs`
- `tools/import-design/browser_capture/capture_protocol.json`
- `tools/import-design/browser_capture/document_canvas.mjs`
- `tools/import-design/browser_capture/document_canvas.test.mjs`
- `tools/import-design/browser_capture/font_faces.integration.test.mjs`
- `tools/import-design/browser_capture/font_faces.mjs`
- `tools/import-design/browser_capture/font_faces.test.mjs`
- `tools/import-design/browser_capture/form_control_theme.mjs`
- `tools/import-design/browser_capture/form_control_theme.test.mjs`
- `tools/import-design/browser_capture/health.mjs`
- `tools/import-design/browser_capture/health.test.mjs`
- `tools/import-design/browser_capture/interaction_executor.mjs`
- `tools/import-design/browser_capture/interaction_plan.mjs`
- `tools/import-design/browser_capture/interaction_plan_protocol.json`
- `tools/import-design/browser_capture/interactions.test.mjs`
- `tools/import-design/browser_capture/lifecycle.mjs`
- `tools/import-design/browser_capture/lifecycle.test.mjs`
- `tools/import-design/browser_capture/materialized_coordinate_space.mjs`
- `tools/import-design/browser_capture/materialized_coordinate_space.test.mjs`
- `tools/import-design/browser_capture/materialized_layout_bindings.mjs`
- `tools/import-design/browser_capture/materialized_layout_bindings.test.mjs`
- `tools/import-design/browser_capture/materialized_paint_bindings.mjs`
- `tools/import-design/browser_capture/materialized_paint_bindings.test.mjs`
- `tools/import-design/browser_capture/materialized_pseudo_bindings.mjs`
- `tools/import-design/browser_capture/materialized_pseudo_bindings.test.mjs`
- `tools/import-design/browser_capture/materialized_text_bindings.mjs`
- `tools/import-design/browser_capture/materialized_text_bindings.test.mjs`
- `tools/import-design/browser_capture/motion_freeze.integration.test.mjs`
- `tools/import-design/browser_capture/native_text_diagnostics.mjs`
- `tools/import-design/browser_capture/native_text_diagnostics.test.mjs`
- `tools/import-design/browser_capture/network_dependencies.mjs`
- `tools/import-design/browser_capture/network_dependencies.test.mjs`
- `tools/import-design/browser_capture/platform_fonts.mjs`
- `tools/import-design/browser_capture/platform_fonts.test.mjs`
- `tools/import-design/browser_capture/renderers.mjs`
- `tools/import-design/browser_capture/renderers.test.mjs`
- `tools/import-design/browser_capture/run_integration.mjs`
- `tools/import-design/browser_capture/run_integration.test.mjs`
- `tools/import-design/browser_capture/runtime_manifest.txt`
- `tools/import-design/browser_capture/security.mjs`
- `tools/import-design/browser_capture/security.test.mjs`
- `tools/import-design/browser_capture/semantics.mjs`
- `tools/import-design/browser_capture/semantics.test.mjs`
- `tools/import-design/browser_capture/settle.mjs`
- `tools/import-design/browser_capture/settle.test.mjs`
- `tools/import-design/browser_capture/text_diagnostics.mjs`
- `tools/import-design/browser_capture/text_diagnostics.test.mjs`
- `tools/import-design/browser_capture/text_diagnostics_native_proof.mjs`
- `tools/import-design/browser_capture/tokens.mjs`
- `tools/import-design/browser_capture/tokens.test.mjs`
- `tools/import-design/browser_capture/vendor_payload.mjs`
- `tools/import-design/browser_capture/vendor_payload.test.mjs`
- `tools/import-validation/README.md`
- `tools/import-validation/RENDERED-PANEL-GATE.md`
- `tools/import-validation/check-source-contracts.py`
- `tools/import-validation/check_agent_panel_invariants.py`
- `tools/import-validation/check_label_coverage.sh`
- `tools/import-validation/check_palette_health.py`
- `tools/import-validation/check_panel_presence.py`
- `tools/import-validation/check_pipeline_stages.py`
- `tools/import-validation/check_vendored_runtime.py`
- `tools/import-validation/chrome_backdrop_opacity_oracle.py`
- `tools/import-validation/chrome_gradient_oracle.py`
- `tools/import-validation/designmd-roundtrip.sh`
- `tools/import-validation/diff_against_reference.py`
- `tools/import-validation/diff_against_reference_regions.py`
- `tools/import-validation/figma-roundtrip.sh`
- `tools/import-validation/fixtures/source-contract-v0/audit-summary.json`
- `tools/import-validation/fixtures/source-contract-v0/golden-expectations.json`
- `tools/import-validation/fixtures/source-contract-v0/importer-overlay.json`
- `tools/import-validation/golden_regression.py`
- `tools/import-validation/importer_differential/__init__.py`
- `tools/import-validation/importer_differential/aggregate.py`
- `tools/import-validation/importer_differential/cli.py`
- `tools/import-validation/importer_differential/core.py`
- `tools/import-validation/importer_differential/form_controls.py`
- `tools/import-validation/importer_differential/geometry_gate.py`
- `tools/import-validation/importer_differential/model.py`
- `tools/import-validation/importer_differential/native_transform.py`
- `tools/import-validation/importer_differential/recognition.py`
- `tools/import-validation/importer_differential/reports.py`
- `tools/import-validation/importer_differential/rescore.py`
- `tools/import-validation/importer_differential/snapshot.py`
- `tools/import-validation/importer_differential/verdicts.py`
- `tools/import-validation/importer_differential/visual.py`
- `tools/import-validation/importer_differential_lab.py`
- `tools/import-validation/jsx-roundtrip.sh`
- `tools/import-validation/live-host-pump-smoke.sh`
- `tools/import-validation/pencil-roundtrip.sh`
- `tools/import-validation/reference-labels-spectr.txt`
- `tools/import-validation/replay-agent-panel.sh`
- `tools/import-validation/rn-roundtrip.sh`
- `tools/import-validation/schemas/importer-differential-benchmark-v1.schema.json`
- `tools/import-validation/schemas/importer-differential-corpus-v1.schema.json`
- `tools/import-validation/schemas/importer-differential-manifest-v1.schema.json`
- `tools/import-validation/schemas/importer-differential-report-v1.schema.json`
- `tools/import-validation/schemas/importer-root-causes-v1.json`
- `tools/import-validation/schemas/importer-source-pattern-v1.schema.json`
- `tools/import-validation/schemas/source-contract-v0.schema.json`
- `tools/import-validation/score_native_panel.py`
- `tools/import-validation/semantic_probes.sh`
- `tools/import-validation/source-contracts.json`
- `tools/import-validation/spectr-roundtrip.sh`
- `tools/import-validation/stitch-roundtrip.sh`
- `tools/import-validation/test_check_agent_panel_invariants.py`
- `tools/import-validation/test_check_palette_health.py`
- `tools/import-validation/test_check_panel_presence.py`
- `tools/import-validation/test_check_vendored_runtime.py`
- `tools/import-validation/test_chrome_gradient_oracle.py`
- `tools/import-validation/test_diff_against_reference.py`
- `tools/import-validation/test_diff_against_reference_regions.py`
- `tools/import-validation/test_importer_differential_registration.py`
- `tools/import-validation/test_score_native_panel.py`
- `tools/import-validation/test_source_contract_schema.py`
- `tools/import-validation/test_source_contracts.py`
- `tools/import-validation/test_text_raster_decomposition.py`
- `tools/import-validation/test_verify_browser_fidelity_receipt.py`
- `tools/import-validation/test_visual_residual_diagnostic.py`
- `tools/import-validation/text_raster_decomposition.py`
- `tools/import-validation/v0-roundtrip.sh`
- `tools/import-validation/verify_browser_fidelity_receipt.py`
- `tools/import-validation/verify_rendered_panel.py`
- `tools/import-validation/viewport_background_diagnostic.py`
- `tools/import-validation/visual_residual_diagnostic.py`

### workflows (3 paths)

- `CMakeLists.txt`
- `tools/cmake/PulpPkgConfigImports.cmake`
- `tools/cmake/PulpWebGpuImportedTarget.cmake`

### docs (7 paths)

- `.agents/skills/import-design/SKILL.md`
- `.agents/skills/import-design/verifier-prompt.md`
- `.claude/commands/import-design.md`
- `CLAUDE.md`
- `DEPENDENCIES.md`
- `NOTICE.md`
- `tools/import-design/IMPORT_DESIGN_MODULE_MAP.md`
