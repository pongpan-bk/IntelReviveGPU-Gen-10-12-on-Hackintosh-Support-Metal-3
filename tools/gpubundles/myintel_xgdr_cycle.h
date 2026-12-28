#ifndef MYINTEL_XGDR_CYCLE_H
#define MYINTEL_XGDR_CYCLE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Runs one full 'XGDR' data-path cycle against MyIntelAccel:
 *   open -> gem_map -> gem_submit -> wsmark set/get ->
 *   wait(marker+1, expect timeout) -> set(marker+1) -> wait(marker+1) ->
 *   gem_unmap -> close
 *
 * Return:
 *   0  PASS    every step matched its expectation
 *   2  PENDING a command answered ENOTSUP (the loaded kext predates it)
 *   1  FAIL    transport error or an unexpected errno
 *
 * verbose != 0 prints one "[XGDR] <step> kr=... errno=..." line per step.
 * Never reports PASS unless the kernel actually answered each step. */
int MyIntelGPUMTLRunXGDRCycle(uint32_t slot, uint64_t bytes, uint32_t marker, int verbose);

#ifdef __cplusplus
}
#endif

#endif /* MYINTEL_XGDR_CYCLE_H */
