/* Refuse to run a host probe whose macOS privacy prompts would reach the user.
 *
 * macOS charges a process's privacy requests (Removable Volumes for anything
 * under /Volumes, Screen Recording, Microphone) to its responsible process,
 * fixed at spawn. A probe started from a cmux shell answers to cmux, which holds
 * the grants the fleet needs, so it never prompts. Launched under lldb
 * (debugserver spawns it), by `xctrace record --launch`, over ssh, or detached
 * from an ssh session, it answers for itself or for sshd, and an ad-hoc signed
 * probe asks again after every rebuild. Attach to a foreground child instead.
 *
 * Every probe calls PULP_PROBE_GUARD() first thing in main(). It returns
 * normally when the probe may run and exits PULP_PROBE_GUARD_EXIT otherwise:
 *   - the probe is its own responsible process: refuse, always;
 *   - the OS gives no answer (the API is missing or returns no pid): refuse,
 *     since a launch the guard cannot judge is not a known-safe one;
 *   - the responsible process is cmux: run;
 *   - the responsible process is something else (sshd, a CI runner) and
 *     PULP_PROBE_UNATTENDED=1: run. Set it only through a ctest ENVIRONMENT
 *     property: CI's VM runners and the build gates start ctest over ssh, and
 *     nobody watches those screens. PULP_TEST_OFFSCREEN does not waive the guard;
 *   - anything else: refuse.
 * There is deliberately no override for a probe that is its own responsible
 * process, the ctest marker included: an environment switch would become the
 * casual bypass the guard exists to stop, and ctest's own children are never
 * self-responsible (lldb, debugserver and xctrace --launch make them so). A probe that must run detached gets a stable signing identity
 * and a reviewed change here first (fleet-handbook docs/owner-steps-2026-12.md).
 * The guard runs in main(), so it cannot protect a probe binary stored on
 * /Volumes that is launched under lldb or by xctrace --launch: dyld asks for
 * Removable Volumes while it opens the executable, before main(). Never launch
 * a probe that way (probe_guard_lint rejects scripts that do). Attaching a
 * debugger or Instruments asks for Developer Tools authorization unless
 * `DevToolsSecurity -status` reports enabled; by default measure in-process
 * instead (Perfetto spans, footprint -p on your own child). The guard's own live control copies its fixture to
 * $TMPDIR and spawns it self-responsible without a debugger.
 * Off macOS the guard does nothing. Header-only C, so a probe built by hand
 * (`cc probe.c -I tools/probe-guard`) needs no link step.
 */
#ifndef PULP_PROBE_GUARD_H
#define PULP_PROBE_GUARD_H

/* sysexits' EX_NOPERM: distinct from every probe's own 1-9 result codes. */
#define PULP_PROBE_GUARD_EXIT 77

enum pulp_probe_guard_verdict {
    PULP_PROBE_GUARD_RUN = 0,
    PULP_PROBE_GUARD_REFUSE_SELF = 1,
    PULP_PROBE_GUARD_REFUSE_OTHER = 2,
    PULP_PROBE_GUARD_REFUSE_UNKNOWN = 3
};

#include <string.h>

/* Pure decision, for tests. `self` and `responsible` are pids (responsible <= 0
 * when unknown); `responsible_name` is the responsible executable's basename. */
static inline enum pulp_probe_guard_verdict pulp_probe_guard_decide(long self, long responsible,
                                                                    const char* responsible_name,
                                                                    const char* unattended_env) {
    if (responsible <= 0)
        return PULP_PROBE_GUARD_REFUSE_UNKNOWN;
    if (responsible == self)
        return PULP_PROBE_GUARD_REFUSE_SELF;
    if (responsible_name && strcmp(responsible_name, "cmux") == 0)
        return PULP_PROBE_GUARD_RUN;
    if (unattended_env && strcmp(unattended_env, "1") == 0)
        return PULP_PROBE_GUARD_RUN;
    return PULP_PROBE_GUARD_REFUSE_OTHER;
}

#if defined(__APPLE__)
#include <libproc.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Exported by libSystem; weak so a missing symbol reads as "unknown". */
extern int responsibility_get_pid_responsible_for_pid(pid_t) __attribute__((weak_import));
#ifdef __cplusplus
}
#endif

static inline void pulp_probe_guard_or_exit(void) {
    const pid_t self = getpid();
    pid_t responsible = 0;
    if (responsibility_get_pid_responsible_for_pid)
        responsible = (pid_t)responsibility_get_pid_responsible_for_pid(self);
    char path[PROC_PIDPATHINFO_MAXSIZE];
    path[0] = '\0';
    if (responsible > 0 && proc_pidpath(responsible, path, sizeof(path)) <= 0)
        path[0] = '\0';
    const char* slash = strrchr(path, '/');
    const char* name = slash ? slash + 1 : path;
    const enum pulp_probe_guard_verdict verdict = pulp_probe_guard_decide(
        (long)self, (long)responsible, name, getenv("PULP_PROBE_UNATTENDED"));
    if (verdict == PULP_PROBE_GUARD_RUN)
        return;
    fprintf(stderr,
            "probe: refusing to run: %s, so macOS would show a privacy prompt "
            "(for example Removable Volumes for /Volumes/*). Run the probe as a "
            "foreground child of a cmux shell; `timeout N ./probe ...` there is fine. "
            "Do not launch it under lldb or xctrace; attach only where "
            "`DevToolsSecurity -status` reports enabled, and otherwise measure "
            "in-process (Perfetto spans, footprint -p). ctest "
            "registrations set PULP_PROBE_UNATTENDED=1 through ENVIRONMENT.\n",
            verdict == PULP_PROBE_GUARD_REFUSE_SELF
                ? "the probe is its own responsible process (launched under lldb or "
                  "xctrace --launch, or detached over ssh)"
            : verdict == PULP_PROBE_GUARD_REFUSE_UNKNOWN
                ? "macOS did not report the probe's responsible process"
                : (name[0] ? name : "an unnamed responsible process"));
    if (verdict == PULP_PROBE_GUARD_REFUSE_OTHER && name[0])
        fprintf(stderr, "probe: responsible process: %s\n", path);
    exit(PULP_PROBE_GUARD_EXIT);
}
#define PULP_PROBE_GUARD() pulp_probe_guard_or_exit()
#else
#define PULP_PROBE_GUARD() ((void)0)
#endif

#endif /* PULP_PROBE_GUARD_H */
