# NEEDS-LEAD

The code repair and focused tests pass, but the required repository gates could not complete in this sandbox.

- Step: run the full required gates on a registered host, then push the existing commit if every runnable gate passes.
- Exact command: `tools/scripts/gates.sh origin/main`
- Bootstrap attempted: `tools/scripts/gates.sh --bootstrap origin/main`
- Bootstrap result: `setup.sh --deps-only --non-interactive` hung in `gates_preflight.py` for more than two minutes and was interrupted. VST3/AudioUnit SDKs and `tools/import-design/jsx-runtime/node_modules` remain absent.
- Working directory: `/Volumes/Atelier/Code/agent-worktrees/lanes/pulp-13441-hold/repo`
- Base: `origin/main`
- Branch: `feat/sha256-object-ids`
- Required push rule: use the normal verified push only after the host gates pass. Do not arm, enqueue, merge, approve, force-push, or bypass hooks.
