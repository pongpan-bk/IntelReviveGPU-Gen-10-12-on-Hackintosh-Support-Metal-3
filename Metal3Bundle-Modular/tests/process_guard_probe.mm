/*
 * process_guard_probe.mm — Gate H
 *
 * Verifies the 6.1.1 Chromium GPU-process rejection in the bundle's process
 * filter (src/Core/ProcessGuard.mm, MyIntelGPUMTLDeviceShouldRejectProcess):
 *
 *   Evidence (2027-01-01 01:16-01:17): Chrome GPU helpers
 *   ("Google Chrome Helper (Aperitif)" with --type=gpu-process) receive a
 *   Metal device via MyIntelAccel but the sandbox/MACF denies MyIntelGPUClient,
 *   so ensureGEMConnection() fails and every commit errors with
 *   "GEM connection unavailable" (domain MyIntelGPU, code -100). Dawn's
 *   QueueMTL.mm:215 aborts -> GPU helper crash-loop while WindowServer is
 *   recovering. 6.1.1 rejects only the GPU helper (by --type=gpu-process) by
 *   default; renderers/utilities stay allowed.
 *
 * The probe textually includes the same ProcessGuard.mm fragment used by the
 * unity composition root so it exercises the real MyIntelGPUMTLDeviceShouldRejectProcess()
 * code, then re-execs itself under symlink names / argv matching Chrome's
 * helper processes and checks the decision in each child.
 *
 * Usage:
 *   process_guard_probe                 run all cases (normal gate)
 *   process_guard_probe --decide <want> child mode: exit 0 if decision matches want
 */

#import <Foundation/Foundation.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <libgen.h>
#include <mach-o/dyld.h>

/* Pull in the exact bundle fragment. It carries MyIntelGPUMTLDeviceShouldRejectProcess()
 * and its static helpers; the only unresolved static declaration in this fragment
 * (myintel_find_method, only used by myintel_forward_unknown) is stubbed below. */
#include "../src/Core/ProcessGuard.mm"

static struct objc_method_description myintel_find_method(Protocol *p, SEL sel, int depth) {
    (void)p; (void)sel; (void)depth;
    struct objc_method_description d = { NULL, NULL };
    return d;
}

static int g_child_mode = 0;
static int g_child_want = 0; /* 1 = reject, 0 = allow */

static int run_decide_child(void) {
    NSString *pn = [[NSProcessInfo processInfo] processName];
    fprintf(stderr, "[gate-h] child processName=\"%s\" getprogname()=\"%s\" argv[1]=%s\n",
            pn ? pn.UTF8String : "(nil)",
            getprogname() ? getprogname() : "(nil)",
            NSProcessInfo.processInfo.arguments.count > 1
                ? NSProcessInfo.processInfo.arguments[1].UTF8String : "(none)");
    BOOL reject = MyIntelGPUMTLDeviceShouldRejectProcess();
    fprintf(stderr, "[gate-h] child decision=%s want=%s\n",
            reject ? "REJECT" : "ALLOW", g_child_want ? "REJECT" : "ALLOW");
    return (reject == (BOOL)g_child_want) ? 0 : 1;
}

typedef struct {
    const char *label;
    const char *linkName;   /* basename used for the symlink -> process name */
    const char *arg1;       /* primary argv[1] type flag (NULL = none) */
    const char *setEnvKey;  /* optional env to force on */
    const char *setEnvVal;
    int wantReject;
} GuardCase;

static int run_case(const char *selfPath, const char *tmpDir, const GuardCase *c) {
    char linkPath[1024];
    snprintf(linkPath, sizeof(linkPath), "%s/%s", tmpDir, c->linkName);
    unlink(linkPath);
    if (symlink(selfPath, linkPath) != 0) {
        perror("symlink");
        return 1;
    }

    pid_t pid = fork();
    if (pid == 0) {
        /* Baseline environment: no global switches or opt-outs. */
        unsetenv("MYINTEL_DISABLE_MTL");
        unsetenv("MYINTEL_MTL");
        unsetenv("MYINTEL_NO_BROWSERS");
        unsetenv("MYINTEL_ALLOW_BROWSER_GPU");
        unsetenv("MYINTEL_ALLOW_TERMINAL");
        unsetenv("MYINTEL_FORCE_WSLOCK_TEST");
        if (c->setEnvKey && c->setEnvVal) setenv(c->setEnvKey, c->setEnvVal, 1);

        char wantArg[8];
        snprintf(wantArg, sizeof(wantArg), "%d", c->wantReject);
        char *argvArr[8];
        int ai = 0;
        argvArr[ai++] = linkPath;
        if (c->arg1) argvArr[ai++] = (char *)c->arg1;
        argvArr[ai++] = (char *)"--decide";
        argvArr[ai++] = wantArg;
        argvArr[ai] = NULL;
        execv(linkPath, argvArr);
        _exit(127);
    }
    if (pid < 0) { perror("fork"); return 1; }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) { perror("waitpid"); return 1; }
    int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    fprintf(stderr, "[gate-h] %-34s %-22s -> %s%s\n",
            c->label, c->arg1 ? c->arg1 : "(no type)",
            ok ? "PASS" : "FAIL",
            ok ? "" : "  <-- decision mismatch");
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        for (int i = 1; i + 1 < argc; ++i) {
            if (strcmp(argv[i], "--decide") == 0) {
                g_child_mode = 1;
                g_child_want = atoi(argv[i + 1]);
                return run_decide_child();
            }
        }

        const char *tmpBase = getenv("TMPDIR");
        char tmpDir[1024];
        snprintf(tmpDir, sizeof(tmpDir), "%spgprobe_%d", (tmpBase && *tmpBase) ? tmpBase : "/tmp/", (int)getpid());
        mkdir(tmpDir, 0700);

        char selfPath[1024];
        uint32_t sz = sizeof(selfPath);
        if (_NSGetExecutablePath(selfPath, &sz) != 0) {
            fprintf(stderr, "[gate-h] _NSGetExecutablePath failed\n");
            return 1;
        }

        /* Detect global kill switches / opt-out files that would change the
         * baseline expectations. The probe never deletes them. */
        NSFileManager *fm = [NSFileManager defaultManager];
        if ([fm fileExistsAtPath:@"/Users/Shared/myintel_nomtl"] ||
            getenv("MYINTEL_DISABLE_MTL") != NULL) {
            fprintf(stderr, "[gate-h] FAIL: global kill switch present; cannot evaluate filter\n");
            return 1;
        }
        if ([fm fileExistsAtPath:@"/var/tmp/myintel_no_browsers"] ||
            [fm fileExistsAtPath:@"/var/tmp/myintel_allow_browser_gpu"] ||
            getenv("MYINTEL_NO_BROWSERS") != NULL ||
            getenv("MYINTEL_ALLOW_BROWSER_GPU") != NULL) {
            fprintf(stderr,
                    "[gate-h] FAIL: browser filter override present in environment/filesystem; "
                    "remove /var/tmp/myintel_no_browsers, /var/tmp/myintel_allow_browser_gpu, "
                    "MYINTEL_NO_BROWSERS, MYINTEL_ALLOW_BROWSER_GPU before running gate\n");
            return 1;
        }

        const GuardCase cases[] = {
            { "Chrome GPU (Aperitif)", "Google Chrome Helper (Aperitif)",
              "--type=gpu-process", NULL, NULL, 1 },
            { "Chrome renderer", "Google Chrome Helper (Aperitif Renderer)",
              "--type=renderer", NULL, NULL, 0 },
            { "Chrome utility", "Google Chrome Helper (Aperitif)",
              "--type=utility", NULL, NULL, 0 },
            { "Non-helper with gpu flag", "SomeApp",
              "--type=gpu-process", NULL, NULL, 0 },
            { "Chrome GPU opt-in env", "Google Chrome Helper (Aperitif)",
              "--type=gpu-process", "MYINTEL_ALLOW_BROWSER_GPU", "1", 0 },
            { "Chrome renderer no-browsers", "Google Chrome Helper (Aperitif Renderer)",
              "--type=renderer", "MYINTEL_NO_BROWSERS", "1", 1 },
            { "Brave GPU helper", "Brave Browser Helper (Beta)",
              "--type=gpu-process", NULL, NULL, 1 },
            { "Chrome Canary GPU", "Google Chrome Canary Helper (GPU)",
              "--type=gpu-process", NULL, NULL, 1 },
            { "Chrome GPU suffix arg", "Google Chrome Helper (Aperitif)",
              "--type=gpu-process=12345", NULL, NULL, 1 },
            { "Chrome Canary renderer", "Google Chrome Canary Helper (Renderer)",
              "--type=renderer", NULL, NULL, 0 },
            { "Edge Beta GPU", "Microsoft Edge Beta Helper (GPU)",
              "--type=gpu-process", NULL, NULL, 1 },
        };

        int fails = 0;
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
            fails += run_case(selfPath, tmpDir, &cases[i]);

        /* Best-effort cleanup of symlinks and dir. */
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            char linkPath[1024];
            snprintf(linkPath, sizeof(linkPath), "%s/%s", tmpDir, cases[i].linkName);
            unlink(linkPath);
        }
        rmdir(tmpDir);

        if (fails) {
            fprintf(stderr, "RESULT: GATE H FAIL (%d case(s))\n", fails);
            return 1;
        }
        fprintf(stderr, "PROCESS FILTER PASS: Chrome GPU process rejected by default; renderer/utility allowed\n");
        fprintf(stderr, "RESULT: GATE H PASS\n");
        return 0;
    }
}
