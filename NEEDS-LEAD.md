# Host handoff

The focused rerun tests pass. The required gate command was run exactly as
`~/bin/leased-build -- tools/scripts/gates.sh origin/main` and stopped in
preflight because this lane lacks the pulp-gpu-ledger merge driver, VST3 and
AudioUnit SDKs, and the JSX runtime dependencies. Run that command on the host
after installing those prerequisites. The missing merge driver is the known lane
clone limitation.

## Host browser check

On a real macOS host with the configured build, run
`ctest --test-dir build -L gui --output-on-failure`.

## Lane lessons applied

- Fail closed on malformed summaries, head mismatches, missing builds, and real failures.
- The tests use the observed command-line response shape and verify exact anchored selection.
- The negative control proves removing the head check would accept a stale summary.
- The change is small and contains no generated artifacts.
- The commit and handoff are written before reporting the incomplete host gate.
