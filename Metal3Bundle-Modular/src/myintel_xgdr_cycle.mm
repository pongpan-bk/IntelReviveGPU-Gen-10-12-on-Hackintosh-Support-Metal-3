/*
 * myintel_xgdr_cycle.mm -- 'XGDR' data path for the Metal plugin bundle.
 *
 * The 'XGDR' user client of MyIntelAccel is the only GPU data path that needs
 * no Apple-private accelerator ABI: a plugin maps a GEM buffer, submits it,
 * and raises/observes a completion marker. This translation unit owns that
 * cycle for the bundle, so the big device implementation only has to include
 * the header.
 *
 * The cycle is deliberately strict: a step counts as done only when the
 * transport returned KERN_SUCCESS AND the kernel errno matched exactly.
 * ENOTSUP is reported as PENDING (loaded kext predates the command), never
 * as success.
 */
#include "myintel_xgdr_cycle.h"

#include "wtl_runtime.h"

#include <stdio.h>

/* Full interface of MyIntelGPUMTLDevice: a category implementation needs the
 * class interface declaration, a forward declaration is not enough. */
#import "MyIntelGPUMTLDriver.hpp"

enum {
    kXGDRCyclePass    = 0,
    kXGDRCycleFail    = 1,
    kXGDRCyclePending = 2,
};

static void xgdrRow(int verbose, const char *label, kern_return_t kr, uint64_t errnoValue)
{
    if (!verbose) return;
    if (kr == KERN_SUCCESS)
        printf("[XGDR] %-34s kr=0x%08x  errno=%llu (%s)\n", label, (unsigned)kr,
               (unsigned long long)errnoValue, mywtl_errno_name(errnoValue));
    else
        printf("[XGDR] %-34s kr=0x%08x  errno=-\n", label, (unsigned)kr);
}

/* Records one step and classifies it:
 *   0 matched · 1 transport error or wrong errno · 2 ENOTSUP (pending). */
static int xgdrExpect(int verbose, const char *label, kern_return_t kr,
                      uint64_t errnoValue, uint64_t expect)
{
    xgdrRow(verbose, label, kr, errnoValue);
    if (kr != KERN_SUCCESS) return kXGDRCycleFail;
    if (errnoValue == MYWTL_ERRNO_NOTSUP) return kXGDRCyclePending;
    return (errnoValue == expect) ? kXGDRCyclePass : kXGDRCycleFail;
}

int MyIntelGPUMTLRunXGDRCycle(uint32_t slot, uint64_t bytes, uint32_t marker, int verbose)
{
    int      rc     = kXGDRCyclePass;
    int      mapped = 0;
    uint64_t e      = 0;
    kern_return_t kr;

    /* The connection is process-global: open is idempotent, close is paired
     * at the end so a harness run leaves no port behind. */
    kr = mywtl_open();
    xgdrRow(verbose, "open type='XGDR'", kr, 0);
    if (kr != KERN_SUCCESS) return kXGDRCycleFail;

    e  = 0;
    kr = mywtl_gem_map(slot, bytes, &e);
    rc = xgdrExpect(verbose, "gem_map", kr, e, MYWTL_ERRNO_OK);
    if (rc == kXGDRCyclePass) mapped = 1;

    if (rc == kXGDRCyclePass) {
        e  = 0;
        kr = mywtl_gem_submit(slot, &e);
        rc = xgdrExpect(verbose, "gem_submit", kr, e, MYWTL_ERRNO_OK);
    }

    if (rc == kXGDRCyclePass) {
        e  = 0;
        kr = mywtl_wsmark_set(slot, marker, &e);
        rc = xgdrExpect(verbose, "wsmark_set", kr, e, MYWTL_ERRNO_OK);
    }

    if (rc == kXGDRCyclePass) {
        uint64_t got = 0;
        e  = 0;
        kr = mywtl_wsmark_get(slot, &got, &e);
        rc = xgdrExpect(verbose, "wsmark_get", kr, e, MYWTL_ERRNO_OK);
        if (rc == kXGDRCyclePass && got != (uint64_t)marker) {
            if (verbose)
                printf("[XGDR] %-34s marker=%llu (expect %u)\n", "wsmark_get value",
                       (unsigned long long)got, marker);
            rc = kXGDRCycleFail;
        } else if (rc == kXGDRCyclePass && verbose) {
            printf("[XGDR] %-34s marker=%llu\n", "wsmark_get value",
                   (unsigned long long)got);
        }
    }

    /* Waiting for marker+1 while the marker is still `marker` must time out:
     * a wait that returns OK here would mean the marker lied. */
    if (rc == kXGDRCyclePass) {
        e  = 0;
        kr = mywtl_wsmark_wait(slot, marker + 1, 30, &e);
        rc = xgdrExpect(verbose, "wsmark_wait +1 (expect timeout)", kr, e,
                        MYWTL_ERRNO_TIMEDOUT);
    }

    if (rc == kXGDRCyclePass) {
        e  = 0;
        kr = mywtl_wsmark_set(slot, marker + 1, &e);
        rc = xgdrExpect(verbose, "wsmark_set +1", kr, e, MYWTL_ERRNO_OK);
    }

    if (rc == kXGDRCyclePass) {
        e  = 0;
        kr = mywtl_wsmark_wait(slot, marker + 1, 1000, &e);
        rc = xgdrExpect(verbose, "wsmark_wait +1 (expect OK)", kr, e, MYWTL_ERRNO_OK);
    }

    /* Unmap whatever was mapped, even after a failure: leaking a GEM slot
     * would make the next run fail for the wrong reason. */
    if (mapped) {
        e  = 0;
        kr = mywtl_gem_unmap(slot, &e);
        const int urc = xgdrExpect(verbose, "gem_unmap", kr, e, MYWTL_ERRNO_OK);
        if (urc == kXGDRCycleFail)                     rc = kXGDRCycleFail;
        else if (urc == kXGDRCyclePending && rc == kXGDRCyclePass) rc = kXGDRCyclePending;
    }

    mywtl_close();
    return rc;
}

/* Methods the offline harness (bundle_harness.mm) calls on the device. Kept
 * as a category here so MyIntelGPUMTLDriver.mm stays untouched apart from one
 * include line and no ivars are involved. */
@interface MyIntelGPUMTLDevice (XGDRPipe)
- (BOOL)xgdrPipeOpen;
- (void)xgdrPipeClose;
- (int)runXGDRCycleWithSlot:(uint32_t)slot byteSize:(uint64_t)bytes marker:(uint32_t)marker;
@end

@implementation MyIntelGPUMTLDevice (XGDRPipe)

- (BOOL)xgdrPipeOpen
{
    return mywtl_open() == KERN_SUCCESS;
}

- (void)xgdrPipeClose
{
    mywtl_close();
}

- (int)runXGDRCycleWithSlot:(uint32_t)slot byteSize:(uint64_t)bytes marker:(uint32_t)marker
{
    return MyIntelGPUMTLRunXGDRCycle(slot, bytes, marker, 1);
}

@end
