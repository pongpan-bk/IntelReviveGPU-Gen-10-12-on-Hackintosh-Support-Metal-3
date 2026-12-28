/*
 * wtl_test.c -- smoke test for the 'XGDR' runtime (tools/wtl_runtime.*).
 *
 * One pass over the whole selector-0 command set:
 *   open -> map slot0 4 KiB -> map slot7 8 MiB -> fence arm ->
 *   submit slot0 -> fence wait 20 ms -> unmap slot0 -> unmap slot7 -> close
 *
 * Exit code:
 *   0  open + both maps + both unmaps succeeded. Submit/fence may be
 *      PENDING-REBOOT (kext older than cmd 0x44 answers ENOTSUP), and a
 *      fence timeout is EXPECTED (see below), not a failure.
 *   1  anything else failed.
 *
 * Why the fence must time out here (verified in provider code):
 *   - fence arm/wait watch the BCS0 completion counter (provider sel 28,
 *     out[1] = getBcsCompleted, advanced by ringPollCompletion(fRingBCS)).
 *   - cmd 0x44 submit forwards to provider sel 3, whose WriteMagic proof
 *     batch (MI_STORE/LRI CS_GPR0) runs on the RCS ring -- it never queues
 *     BCS work, so the BCS counter cannot move and ETIMEDOUT is the
 *     correct fence answer. A real fence completion needs a BCS blit
 *     submit path, which XGDR does not have yet.
 *   - The arm must also happen BEFORE the submit: arming snapshots the
 *     counter, so arming after submitted work would miss it by
 *     construction even on a shared engine.
 */
#include <stdio.h>
#include <stdint.h>

#include "wtl_runtime.h"

#define SLOT_A       0u
#define SLOT_B       7u
#define SLOT_A_BYTES 4096ull
#define SLOT_B_BYTES (8ull * 1024ull * 1024ull)
#define FENCE_MS     20ull

static int gFail;
static int gPending;

static void row(const char *label, kern_return_t kr, uint64_t errnoValue)
{
    if (kr == KERN_SUCCESS)
        printf("%-28s  0x%08x  %2llu (%s)\n", label, (unsigned)kr,
               (unsigned long long)errnoValue, mywtl_errno_name(errnoValue));
    else
        printf("%-28s  0x%08x  -\n", label, (unsigned)kr);
}

/* Required step: transport and errno must both be clean. */
static void required(const char *label, kern_return_t kr, uint64_t errnoValue)
{
    row(label, kr, errnoValue);
    if (kr != KERN_SUCCESS || errnoValue != MYWTL_ERRNO_OK) gFail = 1;
}

/* Optional step: ENOTSUP means "kext predates this cmd, retry after reboot". */
static void optional(const char *label, kern_return_t kr, uint64_t errnoValue)
{
    row(label, kr, errnoValue);
    if (kr != KERN_SUCCESS) {
        gFail = 1;
    } else if (errnoValue == MYWTL_ERRNO_NOTSUP) {
        gPending = 1;
    } else if (errnoValue != MYWTL_ERRNO_OK) {
        gFail = 1;
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("wtl_test -- 'XGDR' selector 0 smoke test\n");
    printf("%-28s  %-10s  %s\n", "step", "kr", "errno");

    uint64_t e = 0;
    kern_return_t kr = mywtl_open();
    row("open type='XGDR'", kr, e);
    if (kr != KERN_SUCCESS) {
        printf("RESULT: FAIL (open)\n");
        return 1;
    }

    e = 0;
    kr = mywtl_gem_map(SLOT_A, SLOT_A_BYTES, &e);
    required("gem_map slot=0 4096", kr, e);
    const int mapAOk = (kr == KERN_SUCCESS && e == MYWTL_ERRNO_OK);

    e = 0;
    kr = mywtl_gem_map(SLOT_B, SLOT_B_BYTES, &e);
    required("gem_map slot=7 8MiB", kr, e);

    /* Fence first: arm snapshots the BCS0 completion counter, so it must
     * precede the submit it is supposed to observe. */
    int armOk = 0;
    if (mapAOk) {
        e = 0;
        kr = mywtl_fence_arm(SLOT_A, &e);
        optional("fence_arm slot=0", kr, e);
        armOk = (kr == KERN_SUCCESS && e == MYWTL_ERRNO_OK);
    }

    if (mapAOk) {
        e = 0;
        kr = mywtl_gem_submit(SLOT_A, &e);
        optional("gem_submit slot=0", kr, e);
    } else {
        printf("%-28s  %-10s  %s\n", "gem_submit slot=0", "-", "skipped (no map)");
    }

    if (armOk) {
        e = 0;
        kr = mywtl_fence_wait(SLOT_A, FENCE_MS, &e);
        row("fence_wait slot=0 20ms", kr, e);
        if (kr != KERN_SUCCESS) {
            gFail = 1;
        } else if (e == MYWTL_ERRNO_NOTSUP) {
            gPending = 1;
        } else if (e == MYWTL_ERRNO_TIMEDOUT) {
            /* Expected: sel3 proof batch runs on RCS, fence watches BCS0. */
            printf("%-28s  %s\n", "fence_wait note",
                   "ETIMEDOUT expected (submit is RCS, fence is BCS0)");
        } else if (e != MYWTL_ERRNO_OK) {
            gFail = 1;
        }
    } else {
        printf("%-28s  %-10s  %s\n", "fence_wait slot=0 20ms", "-", "skipped (not armed)");
    }

    e = 0;
    kr = mywtl_gem_unmap(SLOT_A, &e);
    required("gem_unmap slot=0", kr, e);

    e = 0;
    kr = mywtl_gem_unmap(SLOT_B, &e);
    required("gem_unmap slot=7", kr, e);

    mywtl_close();

    if (gFail) {
        printf("RESULT: FAIL\n");
        return 1;
    }
    if (gPending) printf("PENDING-REBOOT\n");
    printf("RESULT: PASS\n");
    return 0;
}
