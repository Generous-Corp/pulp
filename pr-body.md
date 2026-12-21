Add a fail-closed timeout rerun mode to `tools/scripts/gates.sh`.

The script writes `build/gates-last-run.json` with base, exact head, suite result,
and observed CTest failures. `--rerun-failed FILE` and
`PULP_GATES_RERUN_FAILED=FILE` validate that the summary matches HEAD and contains
only timeout failures, then invoke CTest once with an exact anchored `-R`
selector. Real failures and stale summaries return exit 2.

Focused tests cover timeout selection, head mismatch, real-failure refusal, and
the revert control. The required local gate command reached preflight but could
not continue because this lane lacks the GPU merge driver, VST3/AudioUnit SDKs,
and JSX runtime dependencies. Those host-only checks need to run before push.
