/* Decision tests for pulp_probe_guard.h, independent of how this test was
 * launched: the verdict is exercised through its pure form. */
#include "pulp_probe_guard.h"

#include <stdio.h>
#include <stdlib.h>

static int failures = 0;

static void check(int ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

int main(void) {
    /* A cmux-owned run proceeds; anything else that is not waived is refused. */
    check(pulp_probe_guard_decide(100, 50, "cmux", NULL) == PULP_PROBE_GUARD_RUN,
          "cmux-owned run proceeds");
    check(pulp_probe_guard_decide(100, 100, "probe", NULL) == PULP_PROBE_GUARD_REFUSE_SELF,
          "self-responsible (lldb launch) is refused");
    check(pulp_probe_guard_decide(100, 7, "sshd-session", NULL) ==
              PULP_PROBE_GUARD_REFUSE_OTHER,
          "sshd-session is refused");
    check(pulp_probe_guard_decide(100, 7, "debugserver", NULL) ==
              PULP_PROBE_GUARD_REFUSE_OTHER,
          "debugserver is refused");
    check(pulp_probe_guard_decide(100, 1, "launchd", NULL) == PULP_PROBE_GUARD_REFUSE_OTHER,
          "launchd is refused");
    check(pulp_probe_guard_decide(100, 7, "Terminal", NULL) == PULP_PROBE_GUARD_REFUSE_OTHER,
          "only cmux is a trusted owner");

    /* The ctest marker waives the check; only the exact value 1 counts. */
    check(pulp_probe_guard_decide(100, 7, "sshd-session", "1") == PULP_PROBE_GUARD_RUN,
          "PULP_PROBE_UNATTENDED=1 waives");
    check(pulp_probe_guard_decide(100, 7, "sshd-session", "true") ==
              PULP_PROBE_GUARD_REFUSE_OTHER,
          "PULP_PROBE_UNATTENDED=true does not waive");

    /* PULP_TEST_OFFSCREEN=1 without the marker leaves the guard on: agents set
     * it by hand for off-screen probe runs, the path that raised the dialog. */
    setenv("PULP_TEST_OFFSCREEN", "1", 1);
    unsetenv("PULP_PROBE_UNATTENDED");
    check(pulp_probe_guard_decide(100, 100, "probe", getenv("PULP_PROBE_UNATTENDED")) ==
              PULP_PROBE_GUARD_REFUSE_SELF,
          "PULP_TEST_OFFSCREEN alone does not waive");

    /* There is no override for a self-responsible probe: an environment switch
     * would become the bypass. PULP_PROBE_ALLOW_SELF_RESPONSIBLE is not read. */
    setenv("PULP_PROBE_ALLOW_SELF_RESPONSIBLE", "1", 1);
    check(pulp_probe_guard_decide(100, 100, "probe", NULL) == PULP_PROBE_GUARD_REFUSE_SELF,
          "a self-responsible probe is refused whatever the environment says");

    /* The ctest marker cannot waive a self-responsible probe either: ctest's
     * own children never are, and lldb or xctrace --launch makes them so. */
    check(pulp_probe_guard_decide(100, 100, "probe", "1") == PULP_PROBE_GUARD_REFUSE_SELF,
          "PULP_PROBE_UNATTENDED=1 does not waive a self-responsible probe");

    /* No answer from the OS fails closed: a missing API (0) or an invalid pid
     * (negative) is a launch the guard cannot judge, so it is refused, and the
     * ctest marker does not change that. */
    check(pulp_probe_guard_decide(100, 0, "", NULL) == PULP_PROBE_GUARD_REFUSE_UNKNOWN,
          "a missing responsibility API is refused");
    check(pulp_probe_guard_decide(100, -1, "", NULL) == PULP_PROBE_GUARD_REFUSE_UNKNOWN,
          "an invalid responsible pid is refused");
    check(pulp_probe_guard_decide(100, 0, "", "1") == PULP_PROBE_GUARD_REFUSE_UNKNOWN,
          "the ctest marker does not waive an unknown responsible process");

    if (failures == 0)
        puts("probe guard: all checks passed");
    return failures == 0 ? 0 : 1;
}
