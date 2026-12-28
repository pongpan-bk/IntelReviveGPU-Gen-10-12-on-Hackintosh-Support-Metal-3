/*
 * wtl_runtime.c -- tiny C wrapper over the 'XGDR' user client of MyIntelAccel.
 *
 * One process-global connection, one selector (0), three scalar inputs and
 * one scalar output. Everything else is the caller's business.
 */
#include "wtl_runtime.h"

#include <mach/mach.h>

static io_connect_t gConn = MACH_PORT_NULL;

kern_return_t mywtl_open(void)
{
    if (gConn != MACH_PORT_NULL) return KERN_SUCCESS;

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                  IOServiceMatching("MyIntelAccel"));
    if (svc == MACH_PORT_NULL) return kIOReturnNotFound;

    io_connect_t conn = MACH_PORT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), MYWTL_CLIENT_TYPE, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) return kr;

    gConn = conn;
    return KERN_SUCCESS;
}

void mywtl_close(void)
{
    if (gConn == MACH_PORT_NULL) return;
    IOServiceClose(gConn);
    gConn = MACH_PORT_NULL;
}

/* selector 0: {slot, cmd, arg} -> {errno} */
static kern_return_t mywtl_call(uint32_t slot, uint32_t cmd, uint64_t arg,
                                uint64_t *errnoOut)
{
    if (errnoOut) *errnoOut = 0;
    if (gConn == MACH_PORT_NULL) return kIOReturnNotOpen;

    uint64_t in[3]  = { slot, cmd, arg };
    uint64_t out[1] = { 0 };
    uint32_t outCnt = 1;

    kern_return_t kr = IOConnectCallScalarMethod(gConn, 0, in, 3, out, &outCnt);
    if (kr == KERN_SUCCESS && outCnt >= 1 && errnoOut) *errnoOut = out[0];
    return kr;
}

kern_return_t mywtl_gem_map(uint32_t slot, uint64_t bytes, uint64_t *errnoOut)
{
    return mywtl_call(slot, MYWTL_CMD_GEM_MAP, bytes, errnoOut);
}

kern_return_t mywtl_gem_unmap(uint32_t slot, uint64_t *errnoOut)
{
    return mywtl_call(slot, MYWTL_CMD_GEM_UNMAP, 0, errnoOut);
}

kern_return_t mywtl_gem_submit(uint32_t slot, uint64_t *errnoOut)
{
    return mywtl_call(slot, MYWTL_CMD_GEM_SUBMIT, 0, errnoOut);
}

kern_return_t mywtl_fence_arm(uint32_t slot, uint64_t *errnoOut)
{
    return mywtl_call(slot, MYWTL_CMD_FENCE_ARM, 0, errnoOut);
}

kern_return_t mywtl_fence_wait(uint32_t slot, uint64_t ms, uint64_t *errnoOut)
{
    return mywtl_call(slot, MYWTL_CMD_FENCE_WAIT, ms, errnoOut);
}

/* Same selector-0 call, but asks for a second scalar output (wsmark get). */
static kern_return_t mywtl_call2(uint32_t slot, uint32_t cmd, uint64_t arg,
                                 uint64_t *errnoOut, uint64_t *out1)
{
    if (errnoOut) *errnoOut = 0;
    if (out1) *out1 = 0;
    if (gConn == MACH_PORT_NULL) return kIOReturnNotOpen;

    uint64_t in[3]  = { slot, cmd, arg };
    uint64_t out[2] = { 0, 0 };
    uint32_t outCnt = 2;

    kern_return_t kr = IOConnectCallScalarMethod(gConn, 0, in, 3, out, &outCnt);
    if (kr == KERN_SUCCESS && outCnt >= 1 && errnoOut) *errnoOut = out[0];
    if (kr == KERN_SUCCESS && outCnt >= 2 && out1) *out1 = out[1];
    return kr;
}

kern_return_t mywtl_wsmark_set(uint32_t slot, uint32_t marker, uint64_t *errnoOut)
{
    return mywtl_call(slot, MYWTL_CMD_WSMARK_SET, marker, errnoOut);
}

kern_return_t mywtl_wsmark_get(uint32_t slot, uint64_t *markerOut, uint64_t *errnoOut)
{
    return mywtl_call2(slot, MYWTL_CMD_WSMARK_GET, 0, errnoOut, markerOut);
}

kern_return_t mywtl_wsmark_wait(uint32_t slot, uint32_t target, uint64_t timeoutMs,
                                uint64_t *errnoOut)
{
    uint64_t arg = ((timeoutMs & 0xFFFFFFFFull) << 32) | (uint64_t)target;
    return mywtl_call(slot, MYWTL_CMD_WSMARK_WAIT, arg, errnoOut);
}

const char *mywtl_errno_name(uint64_t errnoValue)
{
    switch (errnoValue) {
    case MYWTL_ERRNO_OK:       return "OK";
    case MYWTL_ERRNO_NOENT:    return "ENOENT";
    case MYWTL_ERRNO_EIO:      return "EIO";
    case MYWTL_ERRNO_NOMEM:    return "ENOMEM";
    case MYWTL_ERRNO_BUSY:     return "EBUSY";
    case MYWTL_ERRNO_INVAL:    return "EINVAL";
    case MYWTL_ERRNO_NOTSUP:   return "ENOTSUP";
    case MYWTL_ERRNO_TIMEDOUT: return "ETIMEDOUT";
    default:                  return "?";
    }
}
