/*
 * wtl_runtime.h -- tiny C wrapper over the 'XGDR' user client of MyIntelAccel.
 *
 * ABI (selector 0, IOConnectCallScalarMethod):
 *   in  scalars: [0] = slot (0..7) · [1] = cmd · [2] = arg
 *   out scalar : [0] = errno (0 only on real success)
 *
 * Two result layers, never conflate them:
 *   kern_return_t = transport (open / call delivered)
 *   errno         = command result carried in scalarOutput[0]
 * A KERN_SUCCESS with errno != 0 is a command failure, not a transport one.
 *
 * The connection is process-global: one mywtl_open() per process, and every
 * call below uses it. Not thread-safe by design (one connection, one caller).
 */
#ifndef WTL_RUNTIME_H
#define WTL_RUNTIME_H

#include <stdint.h>
#include <IOKit/IOKitLib.h>

#ifdef __cplusplus
extern "C" {
#endif

/* IOServiceOpen() client type accepted by MyIntelAccel::newUserClient(). */
#define MYWTL_CLIENT_TYPE 0x58474452u /* 'XGDR' */

/* Selector 0 commands. */
#define MYWTL_CMD_GEM_MAP    0x40u /* arg = byte size                     */
#define MYWTL_CMD_GEM_UNMAP  0x41u /* arg ignored (slot)                  */
#define MYWTL_CMD_FENCE_ARM  0x42u /* arg ignored (slot)                  */
#define MYWTL_CMD_FENCE_WAIT 0x43u /* arg = timeout in ms                 */
#define MYWTL_CMD_GEM_SUBMIT 0x44u /* arg ignored (slot)                  */
#define MYWTL_CMD_WSMARK_SET  0x45u /* arg = frame marker (low 32 bits)   */
#define MYWTL_CMD_WSMARK_GET  0x46u /* out[1] = current marker            */
#define MYWTL_CMD_WSMARK_WAIT 0x47u /* arg = target | timeoutMs<<32       */

/* errno values the kernel returns in scalarOutput[0]. */
#define MYWTL_ERRNO_OK       0u
#define MYWTL_ERRNO_NOENT    2u
#define MYWTL_ERRNO_EIO      5u
#define MYWTL_ERRNO_NOMEM    12u
#define MYWTL_ERRNO_BUSY     16u
#define MYWTL_ERRNO_INVAL    22u
#define MYWTL_ERRNO_NOTSUP   45u
#define MYWTL_ERRNO_TIMEDOUT 60u

#define MYWTL_MAX_SLOTS 8u

/* Opens the first "MyIntelAccel" service with client type 'XGDR'.
 * Idempotent: an already-open connection is returned as success. */
kern_return_t mywtl_open(void);
void mywtl_close(void);

/* Each call: returns the transport result and, when the call completed,
 * writes the kernel errno to *errnoOut (0 is written before the call).
 * errnoOut may be NULL if the caller does not care. */
kern_return_t mywtl_gem_map(uint32_t slot, uint64_t bytes, uint64_t *errnoOut);
kern_return_t mywtl_gem_unmap(uint32_t slot, uint64_t *errnoOut);
kern_return_t mywtl_gem_submit(uint32_t slot, uint64_t *errnoOut);
kern_return_t mywtl_fence_arm(uint32_t slot, uint64_t *errnoOut);
kern_return_t mywtl_fence_wait(uint32_t slot, uint64_t ms, uint64_t *errnoOut);

/* wsmark completion marker (per-connection monotonic frame sequence).
 * set: raise the marker to `marker` (EINVAL if it would go backwards).
 * get: writes the current marker to *markerOut (may be NULL).
 * wait: blocks in-kernel until marker >= target or timeoutMs expires
 * (ETIMEDOUT, clamped to 5000 ms on the kernel side). On a kext that
 * predates 0x45 these answer ENOTSUP, same convention as gem_submit. */
kern_return_t mywtl_wsmark_set(uint32_t slot, uint32_t marker, uint64_t *errnoOut);
kern_return_t mywtl_wsmark_get(uint32_t slot, uint64_t *markerOut, uint64_t *errnoOut);
kern_return_t mywtl_wsmark_wait(uint32_t slot, uint32_t target, uint64_t timeoutMs, uint64_t *errnoOut);

/* Short symbolic name for an errno value ("OK", "ENOTSUP", ...). */
const char *mywtl_errno_name(uint64_t errnoValue);

#ifdef __cplusplus
}
#endif

#endif /* WTL_RUNTIME_H */
