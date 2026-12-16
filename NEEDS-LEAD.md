# Host handoff

The focused Python audit suite passed. The repository gate was started with
`tools/scripts/gates.sh origin/main` and stopped in preflight because this lane
lacks the VST3 and AudioUnit SDKs under `external/` and the JSX runtime
`node_modules` directory. No gate test ran to failure.

Run the configured host gate outside this sandbox with
`~/bin/leased-build -- tools/scripts/gates.sh origin/main`.
The host may bootstrap the missing prerequisites with
`tools/scripts/gates.sh --bootstrap origin/main` before rerunning the gate.
The lane finisher owns the host gate, push, and unarmed PR.
