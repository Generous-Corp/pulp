/* A minimal probe for the launch-guard control test: it only calls the guard.
 * test_probe_guard_launch.c copies it to the internal disk before running it,
 * so even a launch the guard refuses cannot touch a removable volume. */
#include "pulp_probe_guard.h"

int main(void) {
    PULP_PROBE_GUARD();
    return 0;
}
