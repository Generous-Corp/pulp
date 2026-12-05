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
    check(pulp_probe_guard_decide(100, 50, "cmux", NULL, NULL) == PULP_PROBE_GUARD_RUN,
          "cmux-owned run proceeds");
    check(pulp_probe_guard_decide(100, 100, "probe", NULL, NULL) == PULP_PROBE_GUARD_REFUSE_SELF,
          "self-responsible (lldb launch) is refused");
    check(pulp_probe_guard_decide(100, 7, "sshd-session", NULL, NULL) ==
              PULP_PROBE_GUARD_REFUSE_OTHER,
          "sshd-session is refused");
    check(pulp_probe_guard_decide(100, 7, "debugserver", NULL, NULL) ==
              PULP_PROBE_GUARD_REFUSE_OTHER,
          "debugserver is refused");
    check(pulp_probe_guard_decide(100, 1, "launchd", NULL, NULL) == PULP_PROBE_GUARD_REFUSE_OTHER,
          "launchd is refused");
    check(pulp_probe_guard_decide(100, 7, "Terminal", NULL, NULL) == PULP_PROBE_GUARD_REFUSE_OTHER,
          "only cmux is a trusted owner");

    /* The ctest marker waives the check; only the exact value 1 counts. */
    check(pulp_probe_guard_decide(100, 7, "sshd-session", "1", NULL) == PULP_PROBE_GUARD_RUN,
          "PULP_PROBE_UNATTENDED=1 waives");
    check(pulp_probe_guard_decide(100, 7, "sshd-session", "true", NULL) ==
              PULP_PROBE_GUARD_REFUSE_OTHER,
          "PULP_PROBE_UNATTENDED=true does not waive");

    /* PULP_TEST_OFFSCREEN=1 without the marker leaves the guard on: agents set
     * it by hand for off-screen probe runs, the path that raised the dialog. */
    setenv("PULP_TEST_OFFSCREEN", "1", 1);
    unsetenv("PULP_PROBE_UNATTENDED");
    check(pulp_probe_guard_decide(100, 100, "probe", getenv("PULP_PROBE_UNATTENDED"), NULL) ==
              PULP_PROBE_GUARD_REFUSE_SELF,
          "PULP_TEST_OFFSCREEN alone does not waive");

    /* A stable-identity probe may be its own responsible process, nothing else. */
    check(pulp_probe_guard_decide(100, 100, "probe", NULL, "1") == PULP_PROBE_GUARD_RUN,
          "self-responsible allowed for a stable identity");
    check(pulp_probe_guard_decide(100, 7, "sshd-session", NULL, "1") ==
              PULP_PROBE_GUARD_REFUSE_OTHER,
          "the stable-identity allowance does not cover sshd");

    /* No answer from the OS is not evidence of a bad launch. */
    check(pulp_probe_guard_decide(100, 0, "", NULL, NULL) == PULP_PROBE_GUARD_RUN,
          "unknown responsible process runs");

    if (failures == 0)
        puts("probe guard: all checks passed");
    return failures == 0 ? 0 : 1;
}
