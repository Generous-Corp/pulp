## Repair

Create the generated source directory before writing the control-host install-prefix fixture files. This lets the smoke test reach its configuration and installation assertions on CMake versions that do not create missing parents for `file(WRITE)`.

## Verification

- `cmake -DPULP_SOURCE_DIR="$PWD" -DPULP_BUILD_DIR="$PWD/build" -P test/cmake/test_control_host_install_prefix.cmake`
- Negative control: the reviewer reproduced the pre-fix setup failure at both generated-file writes. The installed CMake 4.4 runtime auto-created the parent during the reverted local run, so that failure could not be reproduced locally.
- `python3 ~/.codex/skills/crisp-writing/scripts/check.py --diff origin/main --comments-only` reported zero findings.

Lane lessons applied: the fixture is fail-closed and reaches its assertions, the repair is committed before handoff, and no unrelated test checks were changed.
