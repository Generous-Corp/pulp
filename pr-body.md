Add the Linux platform profile to the Vellum mode ledger audit. The profile models the GPU-enabled Linux test leg with examples disabled and reuses the Windows replay, graph, classification, and rendering path. Linux platform branches are now visible to the audit, and Linux legacy-host tests are reported with evidence for X11, AT-SPI, WebKitGTK, and the legacy host directory.

Linux inventory counts are 1,888 runs-fine, 455 already-retired, 0 needs-ledger, and 10 needs-porting.

The needs-porting registrations are

- pulp-test-atspi-mapping, integrations/legacy-platform-hosts/linux (AT-SPI)
- pulp-test-linux-backends, integrations/legacy-platform-hosts/linux (Avahi/libnotify)
- pulp-test-linux-pure-helpers, integrations/legacy-platform-hosts/linux
- pulp-test-native-gl-surface-x11, X11 host surface
- pulp-test-plugin-view-host-factory, integrations/legacy-platform-hosts/linux (X11)
- pulp-test-text-accessibility-linux, integrations/legacy-platform-hosts/linux (AT-SPI)
- pulp-test-webview-backend-detect, integrations/legacy-platform-hosts/linux (WebKitGTK)
- pulp-test-webview-backend-platform, integrations/legacy-platform-hosts/linux (WebKitGTK)
- pulp-test-x11-resize-echo, integrations/legacy-platform-hosts/linux (X11)
- view-webview-detector-owner, integrations/legacy-platform-hosts/linux (WebKitGTK)

No ledger entries were added to integrations/pulp-vellum/cmake/PulpVellumUiInTreeTests.cmake. The ten Linux porting rows and any future needs-ledger rows are the follow-up for the Linux UI flip. The Linux --check result is clean because this inventory has no needs-ledger rows. The check still exits 1 and names every needs-ledger registration when one is present.

Acceptance evidence

- python3 tools/scripts/test_vellum_mode_ledger_audit.py passed, 19 tests.
- The Linux and Windows branch fixture passed. The fixture uses LINUX and CMAKE_SYSTEM_NAME STREQUAL "Linux" and confirms it is absent from the Windows profile.
- The unknown platform test passed.
- python3 tools/scripts/vellum_mode_ledger_audit.py --platform linux produced the TSV inventory.
- python3 tools/scripts/vellum_mode_ledger_audit.py --platform linux --check exited 0 because there are no needs-ledger rows.
- The Windows output captured at origin/main and the output at this head are byte-identical. Both have SHA-256 fb725c4532cc2320b65852d4fdb8d29bf65c027edb7186383a223eee3b4002be.
- The Linux selftest manifest is test/ctest_script_inputs/tests/vellum-mode-ledger-linux-audit.json.
- tools/scripts/gates.sh origin/main stopped in preflight because this lane has no VST3 or AudioUnit SDKs and no JSX runtime node_modules. No gate test ran to failure. The host handoff records the exact leased command.
- The origin/main source accepted only the windows platform choice. The Linux fixture therefore has no matching audit path before this change.

Follow-up

Add the ten Linux ledger or porting decisions to the Vellum UI ledger in a separate change. Do not wire the Linux --check into a required gate until those decisions are recorded.

Lane lessons applied

The profile refuses unknown platforms, the Windows output is compared against the base control, the fixture exercises the new platform branch, and the change stays limited to the audit, its tests, and the selftest manifest. No generated inventory is committed.

🤖 Generated with [Claude Code](https://claude.com/claude-code)
