/* Live control for the probe launch guard, safe to run anywhere.
 *
 * It needs a launch that makes the probe its own responsible process, the case
 * the guard must refuse. lldb and xctrace --launch do that, but a probe binary
 * stored on /Volumes then asks for Removable Volumes while dyld opens it, before
 * main() and the guard run. So this test never uses them: it copies the fixture
 * to the internal disk ($TMPDIR) and spawns it with the responsibility-disclaim
 * spawn attribute, which makes the child self-responsible without a debugger.
 *
 *   usage: pulp-test-probe-guard-launch <path to pulp-probe-guard-fixture>
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
extern int responsibility_spawnattrs_setdisclaim(posix_spawnattr_t*, int)
    __attribute__((weak_import));

static int failures = 0;

static int copy_file(const char* from, const char* to) {
    int in = open(from, O_RDONLY);
    if (in < 0)
        return -1;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0700);
    if (out < 0) {
        close(in);
        return -1;
    }
    char buf[65536];
    ssize_t n;
    int rc = 0;
    while ((n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) {
            rc = -1;
            break;
        }
    if (n < 0)
        rc = -1;
    close(in);
    close(out);
    return rc;
}

/* Exit code of `path`, spawned self-responsible when `disclaim`, or -1. */
static int run(const char* path, int disclaim, const char* unattended) {
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    if (disclaim && responsibility_spawnattrs_setdisclaim(&attr, 1) != 0) {
        posix_spawnattr_destroy(&attr);
        return -1;
    }
    if (unattended)
        setenv("PULP_PROBE_UNATTENDED", unattended, 1);
    else
        unsetenv("PULP_PROBE_UNATTENDED");
    char* argv[] = {(char*)path, NULL};
    pid_t pid = 0;
    int rc = posix_spawn(&pid, path, NULL, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    if (rc != 0)
        return -1;
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
        return -1;
    return WEXITSTATUS(status);
}

static void expect(int got, int want, const char* what) {
    if (got != want) {
        fprintf(stderr, "FAIL: %s: exit %d, want %d\n", what, got, want);
        ++failures;
    }
}

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <pulp-probe-guard-fixture>\n", argv[0]);
        return 2;
    }
    if (!responsibility_spawnattrs_setdisclaim) {
        puts("SKIP: this macOS has no responsibility-disclaim spawn attribute");
        return 0;
    }
    char tmp[PATH_MAX];
    size_t len = confstr(_CS_DARWIN_USER_TEMP_DIR, tmp, sizeof tmp);
    if (len == 0 || len > sizeof tmp - 40) {
        fprintf(stderr, "no per-user temp dir\n");
        return 2;
    }
    strcat(tmp, "probe-guard-control.XXXXXX");
    if (!mkdtemp(tmp)) {
        perror("mkdtemp");
        return 2;
    }
    /* The temp dir must be on the internal disk, or the control itself could
     * prompt; refuse rather than risk it. */
    if (strncmp(tmp, "/Volumes/", 9) == 0) {
        fprintf(stderr, "temp dir %s is on a removable volume; refusing\n", tmp);
        rmdir(tmp);
        return 2;
    }
    char fixture[PATH_MAX];
    snprintf(fixture, sizeof fixture, "%s/probe-guard-fixture", tmp);
    if (copy_file(argv[1], fixture) != 0) {
        fprintf(stderr, "could not copy %s: %s\n", argv[1], strerror(errno));
        rmdir(tmp);
        return 2;
    }

    /* An ordinary child answers to whatever ran this test (cmux, or sshd for an
     * ssh-started ctest, which the ctest marker covers): the guard lets it run. */
    expect(run(fixture, 0, "1"), 0, "an ordinary child with the ctest marker runs");
    /* A self-responsible child is refused, with or without the marker. */
    expect(run(fixture, 1, NULL), 77, "a self-responsible child is refused");
    expect(run(fixture, 1, "1"), 77, "the ctest marker does not waive a self-responsible child");

    unlink(fixture);
    rmdir(tmp);
    if (failures == 0)
        puts("probe guard launch control: all checks passed");
    return failures == 0 ? 0 : 1;
}
