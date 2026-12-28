#include "MyIntelVCSClient.h"
#include "MyIntelGPU.hpp"
#include "MyIntelRing.hpp"
#include "MyIntelVCSCommand.h"
#include "MyIntelVCS.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <string.h>

#define super IOUserClient
OSDefineMetaClassAndStructors(MyIntelVCSClient, IOUserClient)

#include "myintel_debuglog.h"
#define IODebug(fmt, ...) MYINTEL_DEBUGLOG("MyIntelVCSClient", fmt, ##__VA_ARGS__)

    enum {
        kSubmitCommandBuffer = 0,
        kWaitForCompletion = 1,
        kGetVCSStatus = 2,
        kMapOutputBuffer = 3,
        kUnmapOutputBuffer = 4,
        kGetContextInfo = 5,
        kSubmitVCSWorkload = 6,
        kGemCreate = 7,
        kGemDestroy = 8,
        kGemGetInfo = 9,
        kEngineReset = 10, /* 2.0.251: VDBOX engine reset + diag */
        kEngineDiag = 11,
        kDetileOutput = 14, /* in: srcHandle, dstHandle, width, height, pitch | out: bytesWritten */
    };

/*
 * VCS output buffer mapping table
 * Maps GGTT offsets to user-space addresses for decoded frame access
 */
#define VCS_MAX_MAPPINGS 16

struct VCSOutputMapping {
    uint32_t ggttOffset;
    uint32_t size;
    void *userAddr;
    bool active;
};

static struct {
    VCSOutputMapping mappings[VCS_MAX_MAPPINGS];
    uint32_t count;
} sOutputMappings;

bool MyIntelVCSClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) {
    if (!super::initWithTask(owningTask, securityToken, type, properties)) {
        return false;
    }

    fProvider = NULL;
    fTask = owningTask;
    fOpenCount = 0;

    memset(&sOutputMappings, 0, sizeof(sOutputMappings));
    memset(fGemSlots, 0, sizeof(fGemSlots));
    memset(fExtSlots, 0, sizeof(fExtSlots));
    memset(fSessions, 0, sizeof(fSessions));
    fFenceSerial = 0;

    IODebug("initWithTask: OK");
    return true;
}

bool MyIntelVCSClient::start(IOService *provider) {
    if (!super::start(provider)) {
        return false;
    }

    // provider = the MyIntelVCS IOService nub, not MyIntelGPU directly.
    // Walk up one level: nub -> parent (MyIntelGPU)
    IOService *parent = OSDynamicCast(IOService, provider->getProvider());
    fProvider = OSDynamicCast(MyIntelGPU, parent);
    if (!fProvider) {
        IODebug("ERROR: provider parent is not MyIntelGPU (provider=%p parent=%p)", provider, parent);
        return false;
    }

    /* v3.3.4: retain the provider — same discipline as MyIntelGPUClient::start()
     * so a kext unload / provider stop() cannot free MyIntelGPU (and with it
     * fEngineLock) while this client is still attached. Without this the
     * client's fProvider dangles and every fProvider->… deref (engineReset →
     * vcsFlushPendingQueue → IOLockLock(fEngineLock)) reads recycled memory
     * → GPF (two panics with fEngineLock=0xffff01aa…, a freed-zone echo). */
    fProvider->retain();

    fOpenCount++;
    IODebug("start: VCS client opened (count=%u)", fOpenCount);
    return true;
}

void MyIntelVCSClient::stop(IOService *provider) {
    IODebug("stop: VCS client closing");

    if (fOpenCount > 0) {
        fOpenCount--;
    }

    super::stop(provider);
}

void MyIntelVCSClient::free() {
    IODebug("free");
    freeAllGemBuffers();
    freeAllExternalMappings();
    memset(fSessions, 0, sizeof(fSessions));
    if (fProvider) {
        fProvider->release(); /* v3.3.4: match the retain() in start() */
        fProvider = NULL;
    }
    super::free();
}

IOReturn MyIntelVCSClient::clientClose(void) {
    IODebug("clientClose");
    freeAllGemBuffers();
    freeAllExternalMappings();
    memset(fSessions, 0, sizeof(fSessions));
    terminate();
    return kIOReturnSuccess;
}

/*
 * externalMethod dispatch table
 */
static const IOExternalMethodDispatch sVCSMethodTable[] = {
    /* kSubmitCommandBuffer */
    {MyIntelVCSClient::submitCommandBuffer, 1, 0, 0, 0},
    /* kWaitForCompletion */
    {MyIntelVCSClient::waitForCompletion, 1, 0, 0, 0},
    /* kGetVCSStatus */
    {MyIntelVCSClient::getVCSStatus, 0, 0, 1, 0},
    /* kMapOutputBuffer — in: ggtt, size | out: mapping idx */
    {MyIntelVCSClient::mapOutputBuffer, 2, 0, 1, 0},
    /* kUnmapOutputBuffer */
    {MyIntelVCSClient::unmapOutputBuffer, 1, 0, 0, 0},
    /* kGetContextInfo */
    {MyIntelVCSClient::getContextInfo, 0, 0, 3, 0},
    /* kSubmitVCSWorkload — variable-size structureInput = raw VCS command dwords */
    {MyIntelVCSClient::submitVCSWorkload, 0, kIOUCVariableStructureSize, 0, 0},
    /* kGemCreate — in: size, flags | out: handle, ggttOffset, realSize */
    {MyIntelVCSClient::gemCreate, 2, 0, 3, 0},
    /* kGemDestroy — in: handle */
    {MyIntelVCSClient::gemDestroy, 1, 0, 0, 0},
    /* kGemGetInfo — in: handle | out: ggttOffset, size, flags */
    {MyIntelVCSClient::gemGetInfo, 1, 0, 3, 0},
    /* kEngineReset — 2.0.251: out: esr, ipehr, head, tail, ctl, hwspScratch, lrcScratch, lrcHead */
    {MyIntelVCSClient::engineReset, 0, 0, 8, 0},
    /* kEngineDiag — 2.0.252: read-only 12-scalar engine state dump (no reset) */
    {MyIntelVCSClient::engineDiag, 0, 0, 12, 0},
    /* kMapExternalPhys — map caller-owned VA (IOSurface) into GGTT + PPGTT */
    {MyIntelVCSClient::mapExternalPhys, 2, 0, 1, 0},
    /* kGetDecoderConfig — get decoder config for VideoToolbox (VT needs >= 12 scalar outputs) */
    {MyIntelVCSClient::getDecoderConfig, 0, 0, 12, 0},
    /* kDetileOutput — convert tiled NV12 to linear via BCS blitter */
    {MyIntelVCSClient::detileOutput, 5, 0, 1, 0},

    /* kSetHuCFirmware — 2.0.265: set HuC firmware GGTT offset for DMA load */
    {MyIntelVCSClient::setHuCFirmware, 2, 0, 0, 0},
    /* kSetGuCFirmware — set GuC firmware GGTT offset (loads GuC before HuC) */
    {MyIntelVCSClient::setGuCFirmware, 2, 0, 0, 0},
    {MyIntelVCSClient::submitVCS2Workload, 0, kIOUCVariableStructureSize, 0, 0},
    {MyIntelVCSClient::engineResetVCS2, 0, 0, 8, 0},
    {MyIntelVCSClient::engineDiagVCS2, 0, 0, 12, 0},
    {MyIntelVCSClient::getContextInfoVCS2, 0, 0, 3, 0},
    {MyIntelVCSClient::waitForCompletionVCS2, 1, 0, 1, 0},
    /* kMyVCSMediaSessionBegin */
    {MyIntelVCSClient::sessionBegin, 4, 0, 1, 0},
    /* kMyVCSMediaSessionSubmit — scalars carry ids, structure carries dwords */
    {MyIntelVCSClient::sessionSubmit, 4, kIOUCVariableStructureSize, 1, 0},
    /* kMyVCSMediaSessionWait */
    {MyIntelVCSClient::sessionWait, 3, 0, 2, 0},
    /* kMyVCSMediaSessionEnd */
    {MyIntelVCSClient::sessionEnd, 1, 0, 0, 0},
    /* kMyVCSReadMMIO — read a VDBOX MMIO register (in: offset) */
    {MyIntelVCSClient::readMMIO, 1, 0, 1, 0},
    /* kMyVCSGetUserIrqCount — out: media USER_INTERRUPT IRQ count */
    {MyIntelVCSClient::getUserIrqCount, 0, 0, 1, 0},
};

IOReturn MyIntelVCSClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                          IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) {
    if (selector >= (sizeof(sVCSMethodTable) / sizeof(sVCSMethodTable[0]))) {
        IODebug("ERROR: invalid selector %u", selector);
        return kIOReturnBadArgument;
    }

    dispatch = (IOExternalMethodDispatch *)&sVCSMethodTable[selector];
    target = this;
    reference = NULL;

    /* 5.0.427: serialize a complete user-client transaction at the ABI
     * boundary. The submit call includes GEM/PPGTT preparation, ring emit,
     * and kick; reset and explicit wait selectors use the same outer lock.
     * Do not lock in the ring/reset helpers: their state machines must remain
     * identical to the proven 5.0.422 path. */
    bool serializeVcs = false;
    switch (selector) {
    case kMyVCSSubmitCommandBuffer:
    case kMyVCSSubmitVCSWorkload:
    case kMyVCSMediaSessionSubmit:
    case kMyVCSSubmitVCS2Workload:
        serializeVcs = true;
        break;
    case kMyVCSWaitForCompletion:
    case kMyVCSEngineReset:
    case kMyVCSWaitForCompletionVCS2:
    case kMyVCSEngineResetVCS2:
    case kMyVCSMediaSessionWait:
        serializeVcs = true;
        break;
    default:
        break;
    }

    if (!serializeVcs)
        return super::externalMethod(selector, args, dispatch, target, reference);
    if (!fProvider || !fProvider->fVcsSubmitLock)
        return kIOReturnNotReady;

    IOLockLock(fProvider->fVcsSubmitLock);
    IOReturn kr = super::externalMethod(selector, args, dispatch, target, reference);
    IOLockUnlock(fProvider->fVcsSubmitLock);
    return kr;
}

IOReturn MyIntelVCSClient::clientMemoryForType(uint32_t type, uint32_t *flags, IOMemoryDescriptor **memory) {
    IODebug("clientMemoryForType: type=%u", type);

    /*
     * Phase 9 — GEM CPU mapping: type = MYVCS_GEM_MAP_BASE + handle.
     * Wraps the SAME physical pages the GGTT PTEs point at (zero-copy:
     * CPU writes bitstream here, VDBOX reads via GGTT; decoded pixels
     * written by VDBOX are read back by CPU). LLC-coherent on Gen12+.
     */
    if (type >= MYVCS_GEM_MAP_BASE) {
        uint32_t handle = type - MYVCS_GEM_MAP_BASE;
        if (handle >= VCS_GEM_MAX_HANDLES || !fGemSlots[handle].active || !fGemSlots[handle].buf) {
            return kIOReturnBadArgument;
        }

        MyIntelGEMBuffer *buf = fGemSlots[handle].buf;

        IOMemoryDescriptor *desc = IOBufferMemoryDescriptor::withAddress(buf->cpuAddr, buf->size, kIODirectionInOut);

        if (!desc) {
            return kIOReturnNoMemory;
        }

        *memory = desc;
        *flags = kIOMapAnywhere; /* read-write เป็น default ของ mapping */

        IODebug("clientMemoryForType: GEM handle=%u size=%u ggtt=0x%X", handle, buf->size, buf->ggttOffset);
        return kIOReturnSuccess;
    }

    if (type >= sOutputMappings.count || !sOutputMappings.mappings[type].active) {
        return kIOReturnBadArgument;
    }

    VCSOutputMapping *map = &sOutputMappings.mappings[type];

    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::withBytes(
        (void *)((uintptr_t)fProvider->getApertureVA() + map->ggttOffset), map->size, kIODirectionOutIn, false);

    if (!desc) {
        return kIOReturnNoMemory;
    }

    *memory = desc;
    *flags = kIOMapReadOnly | kIOMapAnywhere;

    return kIOReturnSuccess;
}

/*
 * kSubmitCommandBuffer — submit VCS decode command stream to ring
 *
 * args[0] = command buffer GGTT offset (from user-space mapping)
 * args[1] = command size in dwords
 * args[2] = codec type (0x01=H.264, 0x02=HEVC)
 *
 * Returns: kIOReturnSuccess on submission, error on failure
 */
IOReturn MyIntelVCSClient::submitCommandBuffer(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        return kIOReturnNotReady;
    }

    uint32_t ggttOffset = (uint32_t)args->scalarInput[0];
    uint32_t cmdSize = (uint32_t)args->scalarInput[1];
    uint32_t codec = (uint32_t)args->scalarInput[2];

    IODebug("submitCommandBuffer: ggtt=0x%X size=%u codec=%u", ggttOffset, cmdSize, codec);

    MyIntelRing *ring = self->fProvider->getVCSRing();
    if (!ring || !ringIsInitialized(ring)) {
        IODebug("ERROR: VCS ring not initialized");
        return kIOReturnNotReady;
    }

    if (cmdSize == 0 || cmdSize > 256) {
        IODebug("ERROR: invalid command size %u", cmdSize);
        return kIOReturnBadArgument;
    }

    /*
     * Emit MI_BATCH_BUFFER_START to point to user command buffer,
     * then MI_BATCH_BUFFER_END as safety net.
     */
    uint32_t *cs = ringBegin(ring, 4);
    if (!cs) {
        IODebug("ERROR: ring full, cannot submit");
        return kIOReturnNoMemory;
    }

    /* MI_BATCH_BUFFER_START | GGTT bit */
    *cs++ = 0x18800000 | (1U << 6);
    *cs++ = ggttOffset;

    /* MI_NOOP padding */
    *cs++ = 0x00000000;
    *cs++ = 0x00000000;

    ringAdvance(ring, cs);
    self->fProvider->rpsNotifyEngineActivity();
    ringSubmit(ring, self->fProvider->getRingCallbacks());

    return kIOReturnSuccess;
}

/*
 * kWaitForCompletion — wait until the VCS LRC ring head reaches its tail
 *
 * args[0] = timeout in milliseconds
 */
IOReturn MyIntelVCSClient::waitForCompletion(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        return kIOReturnNotReady;
    }
    return self->waitForRingCompletion(args, self->fProvider->getVCSRing());
}

IOReturn MyIntelVCSClient::waitForCompletionVCS2(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        return kIOReturnNotReady;
    }
    return self->waitForRingCompletion(args, self->fProvider->getVCS2Ring());
}

IOReturn MyIntelVCSClient::waitRingDrain(MyIntelRing *ring, uint32_t timeoutMs, uint32_t *outHead) {
    if (!ring || !ringIsInitialized(ring)) {
        return kIOReturnNotReady;
    }
    if (!ring->lrcInited || !ring->lrcVaddr) {
        return kIOReturnNotReady;
    }

    volatile uint32_t *lrcState = (volatile uint32_t *)((uint8_t *)ring->lrcVaddr + LRC_STATE_OFFSET);
    uint32_t tail = ring->tail & (ring->size - 1);
    uint32_t head = lrcState[CTX_RING_HEAD] & (ring->size - 1);

    /* Fast path: 1ms of 1us micro-polls so short frames finish without a context switch */
    const uint64_t timeoutUs = (uint64_t)timeoutMs * 1000ULL;
    uint64_t waitedUs = 0;
    while (head != tail && waitedUs < timeoutUs && waitedUs < 1000ULL) {
        IODelay(1);
        waitedUs += 1;
        head = lrcState[CTX_RING_HEAD] & (ring->size - 1);
    }

    /* Coarse path: 10us steps to 5ms, then 1ms sleeps so a 2C/4T host is not pinned */
    while (head != tail && waitedUs < timeoutUs && waitedUs < 5000ULL) {
        IODelay(10);
        waitedUs += 10;
        head = lrcState[CTX_RING_HEAD] & (ring->size - 1);
    }

    while (head != tail && waitedUs < timeoutUs) {
        IOSleep(1);
        waitedUs += 1000;
        head = lrcState[CTX_RING_HEAD] & (ring->size - 1);
    }

    if (outHead) {
        *outHead = head;
    }
    if (head != tail) {
        return kIOReturnTimeout;
    }
    /* A reset (ours or another client's) rewinds the ring cursors to 0, which
     * makes head==tail look retired even though the batch was discarded --
     * that is exactly how PROC_A ends up with rc=-3 (destination untouched).
     * The HWSP fence seqno is the only proof the GPU actually retired our
     * submit, so require it to have reached our serial (wrap-safe compare). */
    if (fFenceSerial && ring->hwspVaddr &&
        (int32_t)(ring->hwspVaddr[HWS_SEQNO_DWORD] - fFenceSerial) < 0) {
        return kIOReturnNotReady;
    }
    return kIOReturnSuccess;
}

IOReturn MyIntelVCSClient::waitForRingCompletion(IOExternalMethodArguments *args, MyIntelRing *ring) {
    if (!args || !ring || !ringIsInitialized(ring)) {
        return kIOReturnNotReady;
    }
    if (!ring->lrcInited || !ring->lrcVaddr) {
        return kIOReturnNotReady;
    }

    uint32_t timeoutMs = (args->scalarInputCount > 0) ? (uint32_t)args->scalarInput[0] : 5000;
    uint32_t head = 0;
    IOReturn kr = waitRingDrain(ring, timeoutMs, &head);

    /* Engine stall recovery: if the ring did not drain within the timeout,
     * check for ESR bit 0 (engine halted).  If halted, attempt one GDRST
     * reset and retry the wait once.  This prevents a single decode failure
     * from requiring a full reboot — critical for real-world usability. */
    if (kr != kIOReturnSuccess) {
        uint32_t base = ring->mmioBase;
        uint32_t esr = fProvider->readReg32(base + RING_ESR_OFFSET);
        if (esr & 0x1) {
            const char *engineName = (ring->mmioBase == VCS2_BASE_REAL) ? "VCS2" : "VCS0";
            uint32_t resetDomain = (ring->mmioBase == VCS2_BASE_REAL) ? VCS2_GDRST_DOMAIN : VCS0_GDRST_DOMAIN;
            IODebug("waitForRingCompletion(%s): timeout + ESR bit0 SET — attempting auto-reset", engineName);
            IOReturn resetKr = doEngineResetCore(ring, resetDomain);
            if (resetKr == kIOReturnSuccess) {
                IODebug("waitForRingCompletion(%s): auto-reset OK — retrying wait", engineName);
                head = 0;
                kr = waitRingDrain(ring, timeoutMs, &head);
                if (kr == kIOReturnSuccess) {
                    IODebug("waitForRingCompletion(%s): retry succeeded after auto-reset", engineName);
                } else {
                    IODebug("waitForRingCompletion(%s): retry still timed out after auto-reset", engineName);
                }
            } else {
                IODebug("waitForRingCompletion(%s): auto-reset FAILED (kr=0x%X) — returning timeout", engineName, resetKr);
            }
        }
    }

    if (args->scalarOutputCount > 0) {
        args->scalarOutput[0] = head;
        args->scalarOutputCount = 1;
    }
    return kr;
}

/*
 * kGetVCSStatus — read VCS engine status register
 * Returns: scalarOutput[0] = status value
 */
IOReturn MyIntelVCSClient::getVCSStatus(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        return kIOReturnNotReady;
    }

    uint32_t status = self->fProvider->readReg32(VCS0_BASE_REAL + 0x3C);

    args->scalarOutput[0] = status;
    args->scalarOutputCount = 1;

    return kIOReturnSuccess;
}

/*
 * kMapOutputBuffer — register a decoded frame buffer for user-space access
 *
 * args[0] = GGTT offset of output buffer
 * args[1] = size in bytes
 * Returns: scalarOutput[0] = mapping index (for clientMemoryForType)
 */
IOReturn MyIntelVCSClient::mapOutputBuffer(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self) {
        return kIOReturnNotReady;
    }

    uint32_t ggttOffset = (uint32_t)args->scalarInput[0];
    uint32_t size = (uint32_t)args->scalarInput[1];

    uint32_t idx = sOutputMappings.count;
    if (idx >= VCS_MAX_MAPPINGS) {
        IODebug("ERROR: output mapping table full");
        return kIOReturnNoSpace;
    }

    sOutputMappings.mappings[idx].ggttOffset = ggttOffset;
    sOutputMappings.mappings[idx].size = size;
    sOutputMappings.mappings[idx].userAddr = NULL;
    sOutputMappings.mappings[idx].active = true;
    sOutputMappings.count = idx + 1;

    IODebug("mapOutputBuffer: idx=%u ggtt=0x%X size=%u", idx, ggttOffset, size);

    args->scalarOutput[0] = idx;
    args->scalarOutputCount = 1;

    return kIOReturnSuccess;
}

/*
 * kUnmapOutputBuffer — release a decoded frame buffer mapping
 *
 * args[0] = mapping index
 */
IOReturn MyIntelVCSClient::unmapOutputBuffer(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    uint32_t idx = (uint32_t)args->scalarInput[0];
    if (idx >= sOutputMappings.count) {
        return kIOReturnBadArgument;
    }

    sOutputMappings.mappings[idx].active = false;

    IODebug("unmapOutputBuffer: idx=%u", idx);
    return kIOReturnSuccess;
}

/*
 * kGetContextInfo — return VCS engine info
 *
 * Returns: scalarOutput[0] = VCS0 MMIO base
 *          scalarOutput[1] = ring GGTT offset
 *          scalarOutput[2] = ring size
 */
IOReturn MyIntelVCSClient::getContextInfo(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        return kIOReturnNotReady;
    }

    MyIntelRing *ring = self->fProvider->getVCSRing();

    args->scalarOutput[0] = VCS0_BASE_REAL;
    args->scalarOutput[1] = ring ? ring->ggttOffset : 0;
    args->scalarOutput[2] = ring ? ring->size : 0;
    args->scalarOutputCount = 3;

    return kIOReturnSuccess;
}

/*
 * kSubmitVCSWorkload — submit raw VCS command dwords directly into VCS0 ring
 *
 * structureInput: raw MFX/HCP command dwords (must be 16-byte aligned)
 *
 * Flow: validate → forcewake VDBOX → copy to ring → advance tail → kick GPU
 */
IOReturn MyIntelVCSClient::submitVCSWorkload(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        return kIOReturnNotReady;
    }
    return self->submitVCSWorkloadToRing(args, self->fProvider->getVCSRing());
}

IOReturn MyIntelVCSClient::submitVCS2Workload(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        return kIOReturnNotReady;
    }
    return self->submitVCSWorkloadToRing(args, self->fProvider->getVCS2Ring());
}

IOReturn MyIntelVCSClient::submitVCSWorkloadToRing(IOExternalMethodArguments *args, MyIntelRing *ring) {
    const uint32_t *userCmds = (const uint32_t *)args->structureInput;
    size_t cmdSizeByte = args ? args->structureInputSize : 0;

    if (!args || !userCmds || cmdSizeByte == 0 || (cmdSizeByte % 16) != 0) {
        IODebug("submitVCSWorkload: REJECTED — cmds=%p size=%zu (must be >0, 16-byte aligned)", userCmds, cmdSizeByte);
        return kIOReturnBadArgument;
    }
    return submitDwordsToRing(userCmds, cmdSizeByte, ring);
}

IOReturn MyIntelVCSClient::submitDwordsToRing(const void *userCmds, size_t cmdSizeByte, MyIntelRing *ring,
                                             uint32_t *outFence) {
    MyIntelVCSClient *self = this;
    if (!self->fProvider) {
        return kIOReturnNotReady;
    }

    const uint32_t *cmds = (const uint32_t *)userCmds;
    if (!cmds || cmdSizeByte == 0 || (cmdSizeByte % 16) != 0) {
        return kIOReturnBadArgument;
    }

    uint32_t dwordCount = (uint32_t)(cmdSizeByte / 4);

    if (!ring || !ringIsInitialized(ring)) {
        IODebug("submitVCSWorkload: target VCS ring not initialized");
        return kIOReturnNotReady;
    }
    if (!ring->hwspGgtt) {
        IODebug("submitVCSWorkload: ring HWSP GGTT address is not configured");
        return kIOReturnNotReady;
    }
    const char *engineName = (ring->mmioBase == VCS2_BASE_REAL) ? "VCS2" : "VCS0";

    if (dwordCount > ringSpace(ring) / 4) {
        IODebug("submitVCSWorkload(%s): REJECTED — %u dwords exceeds ring space %u bytes", engineName, dwordCount,
                ringSpace(ring));
        return kIOReturnNoMemory;
    }

    /* Forcewake: wake GT + RENDER domains so VCS ring regs are not gated */
    if (!self->fProvider->forceWakeGet()) {
        IODebug("submitVCSWorkload(%s): forcewake FAILED — engine asleep, aborting", engineName);
        return kIOReturnTimeout;
    }

    /* HuC DMA must run BEFORE the GuC boot: once the GuC owns WOPCM the
     * CPU-side HuC DMA is silently dropped. i915 loads HuC first, then GuC,
     * then authenticates HuC via a GuC action. */
    if (!self->fProvider->fHuCDmad) {
        if (self->fProvider->getFwGgttOffset() != 0 && self->fProvider->getFwSize() != 0) {
            bool hucDma = vcsLoadHuCFirmware(self->fProvider, NULL, NULL, self->fProvider->getFwSize());
            self->fProvider->fHuCDmad = hucDma;
            IODebug("submitVCSWorkload(%s): HuC DMA %s", engineName, hucDma ? "SUCCESS" : "FAILED");
        } else {
            IODebug("submitVCSWorkload(%s): HuC firmware not set (fwGgttOffset=0), skipping DMA", engineName);
        }
    }

    /* Lazy GuC firmware load: on Gen12 the GuC (not the VCR) is the HuC
     * loading agent, so GuC must be running before HuC can authenticate.
     * Client must have called setGuCFirmware() before first HEVC decode. */
    if (!self->fProvider->fGuCLoaded) {
        if (self->fProvider->gucGgttOffset != 0 && self->fProvider->gucSize != 0) {
            bool gucLoaded =
                vcsLoadGuCFirmware(self->fProvider, self->fProvider->gucGgttOffset, self->fProvider->gucSize);
            self->fProvider->fGuCLoaded = gucLoaded;
            IODebug("submitVCSWorkload(%s): lazy GuC firmware load %s", engineName, gucLoaded ? "SUCCESS" : "FAILED");
        } else {
            IODebug("submitVCSWorkload(%s): GuC firmware not set (gucGgttOffset=0), skipping load", engineName);
        }
    }

    /* HuC authentication: HuC image must be in WOPCM and GuC READY. */
    if (!self->fProvider->fHuCLoaded && self->fProvider->fHuCDmad && self->fProvider->fGuCLoaded) {
        bool hucAuth = vcsAuthenticateHuC(self->fProvider);
        self->fProvider->fHuCLoaded = hucAuth;
        IODebug("submitVCSWorkload(%s): HuC authenticate %s", engineName, hucAuth ? "SUCCESS" : "FAILED");
    }

    /* ── PPGTT identity map: map EVERY client GEM buffer into the VCS
     * ring's 4-level PPGTT before kicking.
     *
     * Root cause of Phase-10 READBACK=0 (proved with MI_STORE_DATA_IMM
     * probe): the execlists LRC descriptor uses DESC_LEGACY_64B, so all
     * command data addresses resolve through the context's PPGTT — NOT
     * the GGTT. lrcMapBatchPages() had only ever been called for RCS/BCS
     * batches, so selector-6 workloads ran with every surface/IndObj
     * address unmapped → all VDBOX DMA silently faulted and wrote
     * nothing. Identity map = VA == GGTT offset, so the user-space
     * command stream needs no changes. */
    {
        MyIntelRing *vcsRing = ring;
        if (vcsRing && vcsRing->ppgttPTs) {
            uint32_t mapped = 0;
            for (int i = 0; i < VCS_GEM_MAX_HANDLES; i++) {
                if (!self->fGemSlots[i].active || !self->fGemSlots[i].buf)
                    continue;
                MyIntelGEMBuffer *b = self->fGemSlots[i].buf;
                if (!b->pagesPhys || b->pages == 0)
                    continue;
                if (lrcMapBatchPages(vcsRing, b->ggttOffset, b->pagesPhys, b->pages)) {
                    mapped++;
                } else {
                    /* 5.0.422 fail-closed: a buffer the PPGTT cannot map must
                     * never reach the ring — VDBOX would DMA into unmapped VA
                     * and silently write nothing (the 5.0.421 -3 wedge).
                     * Abort before ringBegin/memcpy/ringSubmit; forcewake was
                     * taken at entry, so put it back exactly once here. */
                    IOLog("VCS abort map %d %X %u %s\n",
                          i, b->ggttOffset, b->pages, engineName);
                    self->fProvider->forceWakePut();
                    return kIOReturnNoMemory;
                }
            }
            IODebug("submitVCSWorkload(%s): PPGTT identity map — %u/%d GEM buffers", engineName, mapped,
                    VCS_GEM_MAX_HANDLES);
        }
    }

    /* The caller holds fVcsSubmitLock for the entire user-client VCS
     * transaction, including ring preparation, submission, and drain. */
    if (dwordCount > ringSpace(ring) / 4) {
        self->fProvider->forceWakePut();
        return kIOReturnNoMemory;
    }
    /* Copy user command dwords into VCS ring buffer */
    uint32_t *cs = ringBegin(ring, dwordCount + 4);
    if (!cs) {
        IODebug("submitVCSWorkload(%s): ringBegin returned NULL (ring full?)", engineName);
        self->fProvider->forceWakePut();
        return kIOReturnNoMemory;
    }

    memcpy(cs, cmds, cmdSizeByte);

    uint32_t *fence = cs + dwordCount;
    /* TLB invalidate rides on the flush that already terminates every VCS
     * batch (i915 gen8_emit_flush_xcs: MI_INVALIDATE_TLB, + MI_INVALIDATE_BSD
     * for the video class) so the batch sees the PPGTT PTEs just written. */
    fence[0] = MI_FLUSH_DW_GGTT_STORE | MI_INVALIDATE_TLB | MI_INVALIDATE_BSD;
    fence[1] = HWS_SEQNO_ADDRESS(ring->hwspGgtt) | MI_FLUSH_DW_USE_GTT;
    fence[2] = 0;
    /* The HWSP completion slot is shared by all clients; allocate its
     * seqno from the shared ring while holding fVcsSubmitLock so process-
     * local counters cannot collide and let one client false-pass another's
     * unfinished fence. */
    uint32_t fenceSeqno = ++ring->currentSeqno;
    self->fFenceSerial = fenceSeqno;
    fence[3] = fenceSeqno;
    ringAdvance(ring, cs + dwordCount + 4);
    self->fProvider->rpsNotifyEngineActivity();
    ringSubmit(ring, self->fProvider->getRingCallbacks());
    if (outFence) {
        *outFence = fenceSeqno;
    }

    self->fProvider->forceWakePut();

    IODebug("submitVCSWorkload(%s): queued %u dwords + fence seqno=%u (%zu bytes)", engineName, dwordCount + 4,
            fenceSeqno, cmdSizeByte + 16);
    return kIOReturnSuccess;
}

static void vdboxDisableClockGating(MyIntelGPU *provider, uint32_t base) {
    provider->writeReg32(base + VDBOX_CGCTL3F10_OFFSET,
                         provider->readReg32(base + VDBOX_CGCTL3F10_OFFSET) | IECPUNIT_CLKGATE_DIS);
    provider->writeReg32(base + VDBOX_CGCTL3F18_OFFSET,
                         provider->readReg32(base + VDBOX_CGCTL3F18_OFFSET) | ALNUNIT_CLKGATE_DIS);
    provider->readReg32(base + VDBOX_CGCTL3F10_OFFSET);
    provider->readReg32(base + VDBOX_CGCTL3F18_OFFSET);
}

/*
 * ─────────────────────────────────────────────
 *  doEngineResetCore — internal reset helper (no args dependency)
 * ─────────────────────────────────────────────
 *  Contains the actual GDRST + ring rewind logic for the explicit
 *  external-method recovery path. Caller must NOT hold forceWake; this function
 *  acquires and releases it.  Returns kIOReturnSuccess on clean self-clear,
 *  kIOReturnTimeout if GDRST does not clear within 10 ms, or
 *  kIOReturnNotReady if the ring is missing/stopping.
 */
IOReturn MyIntelVCSClient::doEngineResetCore(MyIntelRing *ring, uint32_t resetDomain) {
    if (!fProvider || fProvider->isStopping()) {
        return kIOReturnNotReady;
    }
    if (!ring || resetDomain == 0) {
        return kIOReturnNotReady;
    }

    /* fVcsSubmitLock is held by externalMethod around the full reset
     * transaction. Keep this helper's hardware reset sequence independent
     * of locking so ring/reset state remains the established sequence. */
    if (!fProvider->forceWakeGet()) {
        IODebug("doEngineResetCore: forcewake FAILED");
        return kIOReturnTimeout;
    }

    uint32_t base = ring->mmioBase;
    vdboxDisableClockGating(fProvider, base);

    /* 5.0.427: no per-reset DEFERRED gate. This reset runs at the
     * serialized user-client boundary, outside any in-flight submit/wait
     * transaction, and preserves the proven per-picture reset cadence. */

    /* SFC forced-lock protocol (textbook gen11_lock_sfc, intel_reset.c):
     * gate on vdbox_sfc_access, check usage first (incl. HCP usage +
     * paired-VECS lock fallback Wa_14010733141 on Gen12), wait ACK
     * 1000us, re-read usage to decide whether the SFC reset bit belongs
     * in the GDRST domain. Lock is released unconditionally at the end
     * (gen11_unlock_sfc) whenever we asserted it. */
    uint32_t sfcLockReg = 0;
    bool sfcAsserted = false;
    {
        uint32_t phys = ring->engineInstance; /* VCS0=0, VCS2=2 */
        int slot = (base == VCS2_BASE_REAL) ? 1 : 0;
        bool hasSfc = fProvider->fVdboxInstances[slot].hasSfc;
        if (hasSfc) {
            uint32_t statusReg = base + GEN11_VCS_SFC_LOCK_STATUS_OFFSET;
            uint32_t usageReg = statusReg;
            uint32_t ackReg = statusReg;
            uint32_t ackBit = GEN11_VCS_SFC_LOCK_ACK_BIT;
            bool lockToOther = false;
            bool inUse = (fProvider->readReg32(statusReg) & GEN11_VCS_SFC_USAGE_BIT) != 0;
            if (!inUse) {
                /* Wa_14010733141: MFX not using SFC — check HCP usage,
                 * then lock the paired VECS (instance/2) instead. */
                if ((fProvider->readReg32(base + GEN12_HCP_SFC_LOCK_STATUS_OFFSET) &
                     GEN11_VCS_SFC_USAGE_BIT) != 0) {
                    uint32_t vecsBase = VECS0_BASE_REAL; /* phys/2 == 0 for VCS0/VCS2 */
                    sfcLockReg = vecsBase + GEN11_VECS_SFC_FORCED_LOCK_OFFSET;
                    ackReg = vecsBase + GEN11_VECS_SFC_LOCK_ACK_OFFSET;
                    usageReg = vecsBase + GEN11_VECS_SFC_USAGE_OFFSET;
                    ackBit = 1U << 0;
                    lockToOther = true;
                    inUse = true; /* proceed to lock the paired engine */
                }
            }
            if (inUse) {
                if (!lockToOther)
                    sfcLockReg = base + GEN11_VCS_SFC_FORCED_LOCK_OFFSET;
                fProvider->writeReg32(sfcLockReg,
                                      fProvider->readReg32(sfcLockReg) | GEN11_VCS_SFC_FORCED_LOCK_BIT);
                sfcAsserted = true;
                uint32_t ack = 0;
                for (int i = 0; i < 100; i++) { /* 100 x 10us = 1000us textbook budget */
                    ack = fProvider->readReg32(ackReg);
                    if (ack & ackBit)
                        break;
                    IODelay(10);
                }
                bool lockObtained = (fProvider->readReg32(usageReg) & GEN11_VCS_SFC_USAGE_BIT) != 0;
                /* SFC reset bit only when lock state demands resetting the
                 * SFC too: (obtained && !toOther) or (!obtained && toOther). */
                uint32_t sfcResetBit = GEN11_GRDOM_SFC0 << (phys >> 1);
                if (lockObtained != lockToOther)
                    resetDomain |= sfcResetBit;
                else
                    resetDomain &= ~sfcResetBit;
                IODebug("doEngineResetCore: SFC lock ack=0x%08X obtained=%u toOther=%u domain=0x%X", ack,
                        lockObtained ? 1 : 0, lockToOther ? 1 : 0, resetDomain);
            } else {
                IODebug("doEngineResetCore: SFC unused (MFX+HCP) — no forced lock");
            }
        }
    }
    uint32_t esr = fProvider->readReg32(base + RING_ESR_OFFSET);
    uint32_t ipehr = fProvider->readReg32(base + RING_IPEHR_OFFSET);
    uint32_t head = fProvider->readReg32(base + RING_HEAD_REG_OFFSET);
    uint32_t tail = fProvider->readReg32(base + RING_TAIL_REG_OFFSET);
    uint32_t ctl = fProvider->readReg32(base + RING_CTL_REG_OFFSET);

    IODebug("engineReset: pre-reset ESR=0x%08X IPEHR=0x%08X HEAD=0x%X TAIL=0x%X CTL=0x%X", esr, ipehr, head, tail, ctl);

    /* Wa_22011802037 sequence (intel_engine_cs.c:1631-1648): STOP_RING
     * masked-enable in RING_MI_MODE (bit8: 0x01000100), then prefetch disable
     * masked in RING_MODE_GEN7 (bit10: 0x04000400), then wait for MODE_IDLE
     * (MI_MODE bit9) + posting read, all before GDRST. */
    fProvider->writeReg32(base + RING_MI_MODE_REG_OFFSET, 0x01000100u);
    fProvider->writeReg32(base + RING_MODE_GEN7_OFFSET, 0x04000400u);
    {
        bool idle = false;
        for (int w = 0; w < 10000; w++) {
            if (fProvider->readReg32(base + RING_MI_MODE_REG_OFFSET) & (1u << 9)) {
                idle = true;
                break;
            }
            IODelay(10);
        }
        (void)fProvider->readReg32(base + RING_MI_MODE_REG_OFFSET); /* posting read */
        IODebug("engineReset: MODE_IDLE %s", idle ? "reached" : "TIMEOUT");
    }

    /* i915 gen6_hw_domain_reset() repeats GDRST twice on pre-MTL. */
    bool ok = false;
    for (int loop = 0; loop < 2; loop++) {
        fProvider->writeReg32(GEN6_GDRST_REG_OFFSET, resetDomain);
        bool acked = false;
        for (int i = 0; i < 1000; i++) {
            if ((fProvider->readReg32(GEN6_GDRST_REG_OFFSET) & resetDomain) == 0) {
                acked = true;
                break;
            }
            IODelay(10);
        }
        ok = acked;
        if (!acked) {
            break;
        }
    }
    if (ok) {
        IODelay(50);
    }

    /* 2.0.252: GDRST returns the engine to power-on defaults — execlists
     * mode is OFF again and subsequent EL_CTRL_LOAD kicks are silently
     * ignored (i915 re-runs enable_execlists() after every engine reset).
     * Reprogram: DISABLE_LEGACY_MODE, clear STOP_RING, floor CSB ptr. */
    if (ok) {
        /* Only reset software queue state after hardware confirms the reset. */
        if (ring == fProvider->getVCSRing()) {
            ring->head = ring->tail;
            fProvider->vcsFlushPendingQueue();
        } else {
            ringResetSoftware(ring);
        }

        fProvider->writeReg32(base + RING_HEAD_REG_OFFSET, 0);
        fProvider->readReg32(base + RING_HEAD_REG_OFFSET);
        fProvider->writeReg32(base + RING_TAIL_REG_OFFSET, 0);
        fProvider->readReg32(base + RING_TAIL_REG_OFFSET);

        fProvider->writeReg32(base + RING_MODE_GEN7_OFFSET, 0x00080008u);
        fProvider->readReg32(base + RING_MODE_GEN7_OFFSET);
        fProvider->writeReg32(base + RING_MI_MODE_REG_OFFSET, 0x01000000u);
        fProvider->readReg32(base + RING_MI_MODE_REG_OFFSET);
        /* enable_error_interrupt() — domain reset cleared EMR/EIR. */
        fProvider->writeReg32(base + RING_EMR_OFFSET, ~0u);
        fProvider->readReg32(base + RING_EMR_OFFSET);
        fProvider->writeReg32(base + RING_EIR_OFFSET, ~0u);
        fProvider->readReg32(base + RING_EIR_OFFSET);
        fProvider->writeReg32(base + RING_EMR_OFFSET, ~I915_ERROR_INSTRUCTION);
        fProvider->readReg32(base + RING_EMR_OFFSET);
        fProvider->writeReg32(base + RING_CONTEXT_STATUS_PTR_OFFSET, CONTEXT_STATUS_PTR_RESET);
        fProvider->readReg32(base + RING_CONTEXT_STATUS_PTR_OFFSET);
    }

    /* Re-arm the execlist: the domain reset returned the engine to power-on
     * defaults, so the LRC context image it was running is no longer valid
     * (RING_VALID cleared, HW context state lost). The engine then stops
     * consuming the ring — HEAD stays frozen and no later command runs.
     * i915 always follows gen6_hw_domain_reset() with enable_execlists() plus
     * a fresh context load; without that, a single illegal instruction
     * (ESR bit0) wedges the VDBOX until the next reboot. */
    /* No execlist reload here on purpose: the reload rewrites the LRC image's
     * head/tail with the ring's software state (zeroed by the reset) and the
     * next picture then decodes garbage — measured: the 30-frame H.264 golden
     * went from 4/4 (no reload) to 0/3 (reload after every reset). The submit
     * path already reloads the context itself (ringSubmitExeclists writes
     * SQ_CONTENTS + EL_CTRL_LOAD), so the extra reload only destroys state. */

    /* Per-engine HWS state is lost in the domain reset — reprogram it
     * exactly like ringCreate does (HWS PGA ptr + CSB write ptr + STAM). */
    if (ok && ring->hwspGgtt) {
        fProvider->writeReg32(base + RING_HWS_PGA_OFFSET, ring->hwspGgtt);
        fProvider->readReg32(base + RING_HWS_PGA_OFFSET);
        fProvider->writeReg32(base + RING_HWS_STAM_OFFSET, ~0U);
        fProvider->readReg32(base + RING_HWS_STAM_OFFSET);
        if (ring->hwspVaddr) {
            ring->hwspVaddr[HWS_CSB_WRITE_DWORD] = HWS_CSB_ENTRIES_GEN11 - 1;
            memset((uint8_t *)ring->hwspVaddr + HWS_CSB_BUF0_DWORD * 4, 0xFF, HWS_CSB_ENTRIES_GEN11 * sizeof(uint64_t));
        }
    }

    if (ok) {
        vdboxDisableClockGating(fProvider, base);
    }

    uint32_t esr2 = fProvider->readReg32(base + RING_ESR_OFFSET);
    uint32_t head2 = fProvider->readReg32(base + RING_HEAD_REG_OFFSET);
    uint32_t scratch = ring->hwspVaddr ? ring->hwspVaddr[0x800 / 4] : 0;

    IODebug("engineReset: %s — post-reset ESR=0x%08X HEAD=0x%X hwspScratch[0x800]=0x%08X", ok ? "OK" : "TIMEOUT", esr2,
            head2, scratch);

    /* Release the SFC forced lock whenever we asserted it (textbook
     * gen11_unlock_sfc runs for the locked engine unconditionally). */
    if (sfcAsserted) {
        fProvider->writeReg32(sfcLockReg,
                              fProvider->readReg32(sfcLockReg) & ~GEN11_VCS_SFC_FORCED_LOCK_BIT);
        IODebug("doEngineResetCore: SFC unlock issued (reg=0x%X)", sfcLockReg);
    }

    fProvider->forceWakePut();
    return ok ? kIOReturnSuccess : kIOReturnTimeout;
}

/*
 * ─────────────────────────────────────────────
 *  2.0.251 — engineReset: VDBOX engine-level reset (external method)
 * ─────────────────────────────────────────────
 *  An illegal instruction on VDBOX raises ESR bit0 and PERMANENTLY halts
 *  the engine (HEAD frozen, nothing executes until reset). Before 2.0.251
 *  the only recovery was a full reboot. This mirrors i915
 *  gen6_hw_domain_reset() (intel_reset.c): write the engine's GRDOM bit
 *  into GEN6_GDRST (0x941C) and wait for self-clear. VCS0 domain =
 *  GEN6_GRDOM_MEDIA = bit2 (intel_engine_cs.c [VCS0]=GEN11_GRDOM_MEDIA).
 *
 *  Delegates actual reset work to doEngineResetCore() so this path can
 *  also be called internally without a valid IOExternalMethodArguments.
 */
IOReturn MyIntelVCSClient::engineReset(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider || !args) {
        return kIOReturnBadArgument;
    }

    /* Snapshot pre-reset state for diagnostic output scalars */
    MyIntelRing *ring = self->fProvider->getVCSRing();
    uint32_t esr = 0, ipehr = 0, head = 0, tail = 0, ctl = 0;
    if (ring && !self->fProvider->isStopping() && self->fProvider->forceWakeGet()) {
        uint32_t base = ring->mmioBase;
        esr = self->fProvider->readReg32(base + RING_ESR_OFFSET);
        ipehr = self->fProvider->readReg32(base + RING_IPEHR_OFFSET);
        head = self->fProvider->readReg32(base + RING_HEAD_REG_OFFSET);
        tail = self->fProvider->readReg32(base + RING_TAIL_REG_OFFSET);
        ctl = self->fProvider->readReg32(base + RING_CTL_REG_OFFSET);
        self->fProvider->forceWakePut();
    }

    IOReturn kr = self->doEngineResetCore(ring, VCS0_GDRST_DOMAIN);

    if (args->scalarOutputCount >= 8) {
        uint32_t scratch = (ring && ring->hwspVaddr) ? ring->hwspVaddr[0x800 / 4] : 0;
        uint32_t lrcScratch = (ring && ring->lrcVaddr) ? ((uint32_t *)ring->lrcVaddr)[0x800 / 4] : 0;
        uint32_t lrcHead = (ring && ring->lrcInited && ring->lrcVaddr)
                               ? ((uint32_t *)((uint8_t *)ring->lrcVaddr + LRC_STATE_OFFSET))[CTX_RING_HEAD]
                               : 0;
        args->scalarOutput[0] = esr;
        args->scalarOutput[1] = ipehr;
        args->scalarOutput[2] = head;
        args->scalarOutput[3] = tail;
        args->scalarOutput[4] = ctl;
        args->scalarOutput[5] = scratch;    /* HWSP page +0x800 (STORE_INDEX target) */
        args->scalarOutput[6] = lrcScratch; /* LRC PPHWSP +0x800 (alt. interpretation) */
        args->scalarOutput[7] = lrcHead;    /* LRC image CTX_RING_HEAD (HW write-back) */
    }
    return kr;
}

/*
 * ─────────────────────────────────────────────
 *  engineDiag — 2.0.252 read-only engine state dump (selector 11)
 * ─────────────────────────────────────────────
 * MMIO RING_HEAD/TAIL read 0 in execlists mode — the ground truth for
 * "did the engine consume commands" is the LRC image (HW writes
 * CTX_RING_HEAD back into it live) + the HWSP CSB entries. This selector
 * disturbs nothing, so it can run between probe stages without resetting.
 *
 * scalarOutput:
 *   [0] esr          [1] ipehr        [2] lrcHead (image)  [3] lrcTail (image)
 *   [4] csbWritePtr  [5] csb0 lo      [6] hwspScratch+0x800
 *   [7] execStatusLo [8] nopid(0x94)  [9] mmioHead [10] mmioTail [11] ctl
 */
IOReturn MyIntelVCSClient::engineDiag(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        return kIOReturnNotReady;
    }
    MyIntelRing *ring = self->fProvider->getVCSRing();
    if (!ring) {
        return kIOReturnNotReady;
    }
    if (!self->fProvider->forceWakeGet()) {
        return kIOReturnTimeout;
    }

    uint32_t base = ring->mmioBase;
    uint32_t out[12];
    out[0] = self->fProvider->readReg32(base + RING_ESR_OFFSET);
    out[1] = self->fProvider->readReg32(base + RING_IPEHR_OFFSET);
    uint32_t *state =
        (ring->lrcInited && ring->lrcVaddr) ? (uint32_t *)((uint8_t *)ring->lrcVaddr + LRC_STATE_OFFSET) : NULL;
    out[2] = state ? state[CTX_RING_HEAD] : 0;
    out[3] = state ? state[CTX_RING_TAIL] : 0;
    out[4] = ring->hwspVaddr ? ring->hwspVaddr[HWS_CSB_WRITE_DWORD] : 0;
    out[5] = ring->hwspVaddr ? ring->hwspVaddr[HWS_CSB_BUF0_DWORD] : 0;
    out[6] = ring->hwspVaddr ? ring->hwspVaddr[0x800 / 4] : 0;
    out[7] = self->fProvider->readReg32(base + RING_EXECLIST_STATUS_LO_OFFSET);
    out[8] = self->fProvider->readReg32(base + 0x94); /* RING_NOPID — LRI test target */
    out[9] = self->fProvider->readReg32(base + RING_HEAD_REG_OFFSET);
    out[10] = self->fProvider->readReg32(base + RING_TAIL_REG_OFFSET);
    out[11] = self->fProvider->readReg32(base + RING_CTL_REG_OFFSET);

    self->fProvider->forceWakePut();

    uint32_t n = args->scalarOutputCount < 12 ? args->scalarOutputCount : 12;
    for (uint32_t i = 0; i < n; i++) {
        args->scalarOutput[i] = out[i];
    }
    return kIOReturnSuccess;
}

IOReturn MyIntelVCSClient::readMMIO(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider || !args || args->scalarInputCount < 1) {
        return kIOReturnBadArgument;
    }
    uint32_t offset = (uint32_t)args->scalarInput[0];
    if (!self->fProvider->forceWakeGet()) {
        return kIOReturnTimeout;
    }
    uint32_t val = self->fProvider->readReg32(offset);
    self->fProvider->forceWakePut();
    if (args->scalarOutputCount >= 1) {
        args->scalarOutput[0] = val;
    }
    return kIOReturnSuccess;
}

IOReturn MyIntelVCSClient::getUserIrqCount(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider || !args) {
        return kIOReturnBadArgument;
    }
    if (args->scalarOutputCount >= 1) {
        args->scalarOutput[0] = self->fProvider->getMediaUserIrqCount();
    }
    return kIOReturnSuccess;
}

IOReturn MyIntelVCSClient::engineResetVCS2(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider || !args) {
        return kIOReturnBadArgument;
    }

    MyIntelRing *ring = self->fProvider->getVCS2Ring();
    if (!ring || self->fProvider->isStopping()) {
        return kIOReturnNotReady;
    }

    uint32_t base = ring->mmioBase;
    if (!self->fProvider->forceWakeGet()) {
        return kIOReturnTimeout;
    }
    uint32_t esr = self->fProvider->readReg32(base + RING_ESR_OFFSET);
    uint32_t ipehr = self->fProvider->readReg32(base + RING_IPEHR_OFFSET);
    uint32_t head = self->fProvider->readReg32(base + RING_HEAD_REG_OFFSET);
    uint32_t tail = self->fProvider->readReg32(base + RING_TAIL_REG_OFFSET);
    uint32_t ctl = self->fProvider->readReg32(base + RING_CTL_REG_OFFSET);
    self->fProvider->forceWakePut();

    IOReturn kr = self->doEngineResetCore(ring, VCS2_GDRST_DOMAIN);

    if (args->scalarOutputCount >= 8) {
        args->scalarOutput[0] = esr;
        args->scalarOutput[1] = ipehr;
        args->scalarOutput[2] = head;
        args->scalarOutput[3] = tail;
        args->scalarOutput[4] = ctl;
        args->scalarOutput[5] = ring->hwspVaddr ? ring->hwspVaddr[0x800 / 4] : 0;
        args->scalarOutput[6] = ring->lrcVaddr ? ((uint32_t *)ring->lrcVaddr)[0x800 / 4] : 0;
        args->scalarOutput[7] = (ring->lrcInited && ring->lrcVaddr)
                                    ? ((uint32_t *)((uint8_t *)ring->lrcVaddr + LRC_STATE_OFFSET))[CTX_RING_HEAD]
                                    : 0;
    }
    return kr;
}

IOReturn MyIntelVCSClient::engineDiagVCS2(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider || !args) {
        return kIOReturnNotReady;
    }
    MyIntelRing *ring = self->fProvider->getVCS2Ring();
    if (!ring) {
        return kIOReturnNotReady;
    }
    if (!self->fProvider->forceWakeGet()) {
        return kIOReturnTimeout;
    }

    uint32_t base = ring->mmioBase;
    uint32_t out[12];
    out[0] = self->fProvider->readReg32(base + RING_ESR_OFFSET);
    out[1] = self->fProvider->readReg32(base + RING_IPEHR_OFFSET);
    uint32_t *state =
        (ring->lrcInited && ring->lrcVaddr) ? (uint32_t *)((uint8_t *)ring->lrcVaddr + LRC_STATE_OFFSET) : NULL;
    out[2] = state ? state[CTX_RING_HEAD] : 0;
    out[3] = state ? state[CTX_RING_TAIL] : 0;
    out[4] = ring->hwspVaddr ? ring->hwspVaddr[HWS_CSB_WRITE_DWORD] : 0;
    out[5] = ring->hwspVaddr ? ring->hwspVaddr[HWS_CSB_BUF0_DWORD] : 0;
    out[6] = ring->hwspVaddr ? ring->hwspVaddr[0x800 / 4] : 0;
    out[7] = self->fProvider->readReg32(base + RING_EXECLIST_STATUS_LO_OFFSET);
    out[8] = self->fProvider->readReg32(base + 0x94);
    out[9] = self->fProvider->readReg32(base + RING_HEAD_REG_OFFSET);
    out[10] = self->fProvider->readReg32(base + RING_TAIL_REG_OFFSET);
    out[11] = self->fProvider->readReg32(base + RING_CTL_REG_OFFSET);
    self->fProvider->forceWakePut();

    uint32_t count = args->scalarOutputCount < 12 ? args->scalarOutputCount : 12;
    for (uint32_t i = 0; i < count; i++) {
        args->scalarOutput[i] = out[i];
    }
    return kIOReturnSuccess;
}

IOReturn MyIntelVCSClient::getContextInfoVCS2(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider || !args) {
        return kIOReturnNotReady;
    }
    MyIntelRing *ring = self->fProvider->getVCS2Ring();
    args->scalarOutput[0] = VCS2_BASE_REAL;
    args->scalarOutput[1] = ring ? ring->ggttOffset : 0;
    args->scalarOutput[2] = ring ? ring->size : 0;
    args->scalarOutputCount = 3;
    return ring ? kIOReturnSuccess : kIOReturnNotReady;
}

/*
 * kMyVCSMapExternalPhys — map a caller-owned virtual range (e.g. an IOSurface's
 * base address) into GGTT + the VCS ring PPGTT identity map.
 *
 * The range is resolved inside the CALLING task via
 * IOMemoryDescriptor::withAddressRange(), so a client can only ever map memory
 * it already owns — there is no way to name arbitrary physical memory.
 *
 * scalarInput[0]  = user VA of the range (IOSurfaceGetBaseAddress())
 * scalarInput[1]  = size in bytes
 * scalarOutput[0] = GGTT offset on success, 0 on failure
 */
IOReturn MyIntelVCSClient::mapExternalPhys(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider || !self->fTask) {
        return kIOReturnNotReady;
    }

    if (args->scalarInputCount < 2 || args->scalarOutputCount < 1) {
        return kIOReturnBadArgument;
    }

    args->scalarOutput[0] = 0;
    args->scalarOutputCount = 1;

    uint64_t userAddr = args->scalarInput[0];
    uint64_t size = args->scalarInput[1];

    if (userAddr == 0 || size == 0 || size > GEM_MAX_BUFFER_SIZE) {
        IODebug("mapExternalPhys: REJECTED va=0x%llx size=%llu", (unsigned long long)userAddr,
                (unsigned long long)size);
        return kIOReturnBadArgument;
    }

    MyIntelRing *vcsRing = self->fProvider->getVCSRing();
    if (!vcsRing || !vcsRing->ppgttPTs) {
        return kIOReturnNotReady;
    }

    int slot = -1;
    for (int i = 0; i < VCS_EXT_MAX_SLOTS; i++) {
        if (!self->fExtSlots[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        IODebug("mapExternalPhys: REJECTED — external slot table full");
        return kIOReturnNoSpace;
    }

    IOMemoryDescriptor *mem = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)userAddr, (mach_vm_size_t)size,
                                                                   kIODirectionInOut, self->fTask);
    if (!mem) {
        IODebug("mapExternalPhys: withAddressRange FAILED va=0x%llx", (unsigned long long)userAddr);
        return kIOReturnBadArgument;
    }

    IOReturn pr = mem->prepare(kIODirectionInOut);
    if (pr != kIOReturnSuccess) {
        mem->release();
        return pr;
    }

    const uint32_t pageCount = (uint32_t)((size + GEM_PAGE_MASK) >> GEM_PAGE_SHIFT);
    uint64_t *pages = (uint64_t *)IOMalloc(pageCount * sizeof(uint64_t));
    if (!pages) {
        mem->complete(kIODirectionInOut);
        mem->release();
        return kIOReturnNoMemory;
    }

    bool ok = true;
    for (uint32_t i = 0; i < pageCount; i++) {
        IOByteCount segLen = 0;
        addr64_t phys = mem->getPhysicalSegment((IOByteCount)((uint64_t)i << GEM_PAGE_SHIFT), &segLen, 0);
        if (phys == 0 || segLen == 0) {
            ok = false;
            break;
        }
        pages[i] = (uint64_t)phys & ~(uint64_t)GEM_PAGE_MASK;
    }

    /* GGTT first: MFX/HCP command dwords carry GGTT offsets, not raw phys. */
    uint32_t ggttOffset = 0;
    if (ok) {
        ggttOffset = ggttBindExternalPages(pages, pageCount, self->fProvider->getGsm(), self->fProvider->getGttTotal(),
                                           &MyIntelGPU::ggttInvalidateTrampoline, self->fProvider);
        if (ggttOffset != 0) {
            ok = lrcMapBatchPages(vcsRing, ggttOffset, pages, pageCount);
        } else {
            ok = false;
        }
    }
    IOFree(pages, pageCount * sizeof(uint64_t));

    if (!ok) {
        if (ggttOffset != 0) {
            ggttUnbindExternalPages(ggttOffset, pageCount, self->fProvider->getGsm(),
                                    self->fProvider->getGttTotal(), &MyIntelGPU::ggttInvalidateTrampoline,
                                    self->fProvider);
        }
        mem->complete(kIODirectionInOut);
        mem->release();
        IODebug("mapExternalPhys: FAILED va=0x%llx size=%llu", (unsigned long long)userAddr, (unsigned long long)size);
        return kIOReturnNoMemory;
    }

    self->fExtSlots[slot].mem = mem;
    self->fExtSlots[slot].ggttOffset = ggttOffset;
    self->fExtSlots[slot].pageCount = pageCount;
    self->fExtSlots[slot].active = true;

    self->fProvider->ggttInvalidate();

    args->scalarOutput[0] = ggttOffset;
    args->scalarOutputCount = 1;

    IODebug("mapExternalPhys: OK slot=%d va=0x%llx size=%llu pages=%u ggtt=0x%X", slot, (unsigned long long)userAddr,
            (unsigned long long)size, pageCount, ggttOffset);
    return kIOReturnSuccess;
}

/*
 * ─────────────────────────────────────────────
 *  Phase 9 — GEM Buffer Allocation (user-space ABI)
 * ─────────────────────────────────────────────
 *
 *  จองบัฟเฟอร์ 2 ชนิดตาม roadmap:
 *    - Source Buffer      : H.264 bitstream (CPU write → GPU read)
 *    - Destination Surface: decoded NV12    (GPU write → CPU read)
 *  ทั้งคู่ bind เข้า GGTT จริง → VDBOX DMA ถึงโดยตรง
 */

/*
 * kGemCreate — allocate a GGTT-bound GEM buffer for this client
 *
 * scalarInput[0]  = requested size in bytes (page-aligned up)
 * scalarInput[1]  = flags (MYVCS_GEM_SOURCE / MYVCS_GEM_SURFACE)
 * scalarOutput[0] = handle (index into per-client slot table)
 * scalarOutput[1] = GGTT offset (for MFX command dwords)
 * scalarOutput[2] = actual (aligned) size
 */
IOReturn MyIntelVCSClient::gemCreate(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        return kIOReturnNotReady;
    }

    uint32_t size = (uint32_t)args->scalarInput[0];
    uint32_t flags = (uint32_t)args->scalarInput[1];

    if (size == 0 || size > GEM_MAX_BUFFER_SIZE) {
        IODebug("gemCreate: REJECTED — invalid size %u", size);
        return kIOReturnBadArgument;
    }

    int slot = -1;
    for (int i = 0; i < VCS_GEM_MAX_HANDLES; i++) {
        if (!self->fGemSlots[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        IODebug("gemCreate: REJECTED — handle table full");
        return kIOReturnNoSpace;
    }

    /* CPU+GPU both directions always on: source=CPU write/GPU read,
     * surface=GPU write/CPU read — LLC-coherent, no flush needed */
    flags |= GEM_FLAG_CPU_READ | GEM_FLAG_CPU_WRITE | GEM_FLAG_GPU_READ | GEM_FLAG_GPU_WRITE;

    MyIntelGEMBuffer *buf =
        gemBufferCreate(size, flags, self->fProvider->getGsm(), self->fProvider->getGttTotal(),
                        (void *)self->fProvider->getApertureVA(), self->fProvider->getApertureSize(),
                        &MyIntelGPU::ggttInvalidateTrampoline, self->fProvider);

    if (!buf) {
        IODebug("gemCreate: gemBufferCreate FAILED (size=%u)", size);
        return kIOReturnNoMemory;
    }

    /* PTEs just written — invalidate GGTT TLB so VDBOX sees them */
    self->fProvider->ggttInvalidate();

    self->fGemSlots[slot].buf = buf;
    self->fGemSlots[slot].active = true;

    args->scalarOutput[0] = (uint64_t)slot;
    args->scalarOutput[1] = buf->ggttOffset;
    args->scalarOutput[2] = buf->size;
    args->scalarOutputCount = 3;

    IODebug("gemCreate: OK — handle=%d ggtt=0x%X size=%u flags=0x%X", slot, buf->ggttOffset, buf->size, flags);
    return kIOReturnSuccess;
}

/*
 * kGemDestroy — free a GEM buffer owned by this client
 *
 * scalarInput[0] = handle
 */
IOReturn MyIntelVCSClient::gemDestroy(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self) {
        return kIOReturnNotReady;
    }

    uint32_t handle = (uint32_t)args->scalarInput[0];
    if (handle >= VCS_GEM_MAX_HANDLES || !self->fGemSlots[handle].active) {
        return kIOReturnBadArgument;
    }

    MyIntelGEMBuffer *buf = self->fGemSlots[handle].buf;
    self->fGemSlots[handle].active = false;
    self->fGemSlots[handle].buf = NULL;

    if (buf && self->fProvider) {
        gemBufferDestroy(buf, self->fProvider->getGsm(), &MyIntelGPU::ggttInvalidateTrampoline, self->fProvider);
        self->fProvider->ggttInvalidate();
    }

    IODebug("gemDestroy: handle=%u freed", handle);
    return kIOReturnSuccess;
}

/*
 * kGemGetInfo — query a GEM buffer (GGTT offset for command dwords)
 *
 * scalarInput[0]  = handle
 * scalarOutput[0] = GGTT offset
 * scalarOutput[1] = size
 * scalarOutput[2] = flags
 */
IOReturn MyIntelVCSClient::gemGetInfo(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self) {
        return kIOReturnNotReady;
    }

    uint32_t handle = (uint32_t)args->scalarInput[0];
    if (handle >= VCS_GEM_MAX_HANDLES || !self->fGemSlots[handle].active || !self->fGemSlots[handle].buf) {
        return kIOReturnBadArgument;
    }

    MyIntelGEMBuffer *buf = self->fGemSlots[handle].buf;

    args->scalarOutput[0] = buf->ggttOffset;
    args->scalarOutput[1] = buf->size;
    args->scalarOutput[2] = buf->flags;
    args->scalarOutputCount = 3;

    return kIOReturnSuccess;
}

/*
 * freeAllGemBuffers — release every slot still active (clientClose/free)
 *
 * กัน client ปิดตัวทิ้ง buffer ค้างใน GGTT (PTE ค้าง = aperture รู่ว)
 */
void MyIntelVCSClient::freeAllGemBuffers(void) {
    bool any = false;

    for (int i = 0; i < VCS_GEM_MAX_HANDLES; i++) {
        if (fGemSlots[i].active && fGemSlots[i].buf) {
            if (fProvider) {
                /* W2: drop the PPGTT identity mapping this buffer got at submit
                 * time before the GGTT range is recycled (TLB invalidated). */
                fProvider->ppgttUnmapBatch(fGemSlots[i].buf->ggttOffset, fGemSlots[i].buf->pages);
                gemBufferDestroy(fGemSlots[i].buf, fProvider->getGsm(), &MyIntelGPU::ggttInvalidateTrampoline,
                                 fProvider);
            }
            fGemSlots[i].buf = NULL;
            fGemSlots[i].active = false;
            any = true;
        }
    }

    if (any && fProvider) {
        fProvider->ggttInvalidate();
        IODebug("freeAllGemBuffers: released all GEM buffers");
    }
}

/*
 * freeAllExternalMappings — unbind every external (IOSurface) GGTT region
 * still live (clientClose/free), so the aperture does not leak on close.
 * The ring PPGTT entries are left in place: lrcMapBatchPages has no unmapper.
 */
void MyIntelVCSClient::freeAllExternalMappings(void) {
    bool any = false;

    for (int i = 0; i < VCS_EXT_MAX_SLOTS; i++) {
        if (fExtSlots[i].active) {
            bool unbound = true;
            if (fProvider && fExtSlots[i].ggttOffset != 0) {
                /* W2: the batch PPGTT entry is written at submit time, so it
                 * must go before the GGTT range is handed back. */
                fProvider->ppgttUnmapBatch(fExtSlots[i].ggttOffset, fExtSlots[i].pageCount);
                unbound = ggttUnbindExternalPages(fExtSlots[i].ggttOffset, fExtSlots[i].pageCount, fProvider->getGsm(),
                                                  fProvider->getGttTotal(),
                                                  &MyIntelGPU::ggttInvalidateTrampoline, fProvider);
            }
            if (!unbound)
                continue; /* 5.0.421 fail-closed: retain mapping quarantined */
            if (fExtSlots[i].mem) {
                fExtSlots[i].mem->complete(kIODirectionInOut);
                fExtSlots[i].mem->release();
            }
            fExtSlots[i].mem = NULL;
            fExtSlots[i].ggttOffset = 0;
            fExtSlots[i].pageCount = 0;
            fExtSlots[i].active = false;
            any = true;
        }
    }

    if (any && fProvider) {
        fProvider->ggttInvalidate();
        IODebug("freeAllExternalMappings: released all external bindings");
    }
}

/*
 * kDetileOutput — convert tiled NV12 (TileYs) to linear
 *
 * The VDBOX writes the NV12 destination in a fixed Y-major tiled layout
 * (4 KB "TileYs": 128-byte columns x 32 rows, internally 16-byte x 32-row
 * 512 B sub-blocks) that the MFX surface-state tile bits do NOT change
 * (empirically identical for tile modes 0..3), so the detile is mandatory.
 * Done on the CPU from the GEM kernel mappings (srcBuf/dstBuf->cpuAddr);
 * the H.264 decode itself stays entirely in hardware. Bit-exact vs golden:
 *   dst[y*pitch + x] = src[(y/32)*(pitch/16)*512 + (x/16)*512
 *                          + (y%32)*16 + (x%16)]
 *
 * scalarInput[0] = srcHandle (tiled GEM)
 * scalarInput[1] = dstHandle (linear GEM)
 * scalarInput[2] = width
 * scalarInput[3] = height
 * scalarInput[4] = pitch (bytes/row, linear)
 * scalarOutput[0] = bytesWritten (pitch * height * 3 / 2)
 */
IOReturn MyIntelVCSClient::detileOutput(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        IODebug("detileOutput: no self or provider");
        return kIOReturnNotReady;
    }

    uint32_t srcHandle = (uint32_t)args->scalarInput[0];
    uint32_t dstHandle = (uint32_t)args->scalarInput[1];
    uint32_t width = (uint32_t)args->scalarInput[2];
    uint32_t height = (uint32_t)args->scalarInput[3];
    uint32_t pitch = (uint32_t)args->scalarInput[4];

    IODebug("detileOutput: src=%u dst=%u %ux%u pitch=%u", srcHandle, dstHandle, width, height, pitch);

    if (srcHandle >= VCS_GEM_MAX_HANDLES || dstHandle >= VCS_GEM_MAX_HANDLES) {
        IODebug("detileOutput: invalid handle");
        return kIOReturnBadArgument;
    }
    if (!self->fGemSlots[srcHandle].active || !self->fGemSlots[dstHandle].active) {
        IODebug("detileOutput: inactive handle");
        return kIOReturnBadArgument;
    }

    MyIntelGEMBuffer *srcBuf = self->fGemSlots[srcHandle].buf;
    MyIntelGEMBuffer *dstBuf = self->fGemSlots[dstHandle].buf;
    if (!srcBuf || !dstBuf) {
        IODebug("detileOutput: NULL buffer");
        return kIOReturnBadArgument;
    }

    uint32_t frameSize = pitch * height * 3 / 2;
    if (dstBuf->size < frameSize) {
        IODebug("detileOutput: dst buffer too small (%u < %u)", dstBuf->size, frameSize);
        return kIOReturnBadArgument;
    }

    const uint8_t *ts = (const uint8_t *)srcBuf->cpuAddr;
    uint8_t *ld = (uint8_t *)dstBuf->cpuAddr;
    if (!ts || !ld) {
        IODebug("detileOutput: missing CPU mapping (src=%p dst=%p)", ts, ld);
        return kIOReturnNotReady;
    }

    const uint32_t TW = 16u, TH = 32u;
    const uint32_t cols = pitch / TW;
    const uint32_t rows = height + height / 2u;
    const uint64_t need = (uint64_t)pitch * rows;

    if (pitch == 0 || cols == 0 || (uint64_t)srcBuf->size < need) {
        IODebug("detileOutput: src too small (%u < %llu) for %ux%u pitch=%u", srcBuf->size, (unsigned long long)need,
                width, height, pitch);
        return kIOReturnBadArgument;
    }

    for (uint32_t py = 0; py < rows; py++) {
        const uint8_t *trow = ts + (size_t)(py / TH) * cols * TW * TH + (size_t)(py % TH) * TW;
        uint8_t *drow = ld + (size_t)py * pitch;
        uint32_t x = 0;
        for (; x + TW <= width; x += TW) {
            const uint64_t *src64 = (const uint64_t *)(trow + (size_t)(x / TW) * TW * TH);
            uint64_t *dst64 = (uint64_t *)(drow + x);
            dst64[0] = src64[0];
            dst64[1] = src64[1];
        }
        for (; x < width; x++)
            drow[x] = trow[(size_t)(x / TW) * TW * TH + (x % TW)];
    }

    args->scalarOutput[0] = frameSize;
    args->scalarOutputCount = 1;
    IODebug("detileOutput: SUCCESS (CPU TileYs detile) bytes=%u", frameSize);
    return kIOReturnSuccess;
}

/*
 * kMyVCSSetHuCFirmware — set HuC firmware GGTT offset for DMA load
 * (selector 15, 2.0.265)
 *
 * in:  scalarInput[0] = GEM handle, scalarInput[1] = size (bytes)
 * out: none
 */
IOReturn MyIntelVCSClient::setHuCFirmware(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        IODebug("setHuCFirmware: no self or provider");
        return kIOReturnNotReady;
    }

    uint32_t handle = (uint32_t)args->scalarInput[0];
    uint32_t size = (uint32_t)args->scalarInput[1];

    IODebug("setHuCFirmware: handle=%u size=%u", handle, size);

    if (handle >= VCS_GEM_MAX_HANDLES || !self->fGemSlots[handle].active) {
        IODebug("setHuCFirmware: invalid or inactive handle %u", handle);
        return kIOReturnBadArgument;
    }

    MyIntelGEMBuffer *buf = self->fGemSlots[handle].buf;
    if (!buf) {
        IODebug("setHuCFirmware: NULL buffer for handle %u", handle);
        return kIOReturnBadArgument;
    }

    if (size > buf->size) {
        IODebug("setHuCFirmware: size %u exceeds buffer size %u", size, buf->size);
        return kIOReturnBadArgument;
    }

    /* Set firmware info on provider for vcsLoadHuCFirmware() to use */
    self->fProvider->fwGgttOffset = buf->ggttOffset;
    self->fProvider->fwSize = size;

    IODebug("setHuCFirmware: SUCCESS — fwGgttOffset=0x%X fwSize=%u", self->fProvider->fwGgttOffset,
            self->fProvider->fwSize);
    return kIOReturnSuccess;
}

IOReturn MyIntelVCSClient::setGuCFirmware(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        IODebug("setGuCFirmware: no self or provider");
        return kIOReturnNotReady;
    }

    uint32_t handle = (uint32_t)args->scalarInput[0];
    uint32_t size = (uint32_t)args->scalarInput[1];

    IODebug("setGuCFirmware: handle=%u size=%u", handle, size);

    if (handle >= VCS_GEM_MAX_HANDLES || !self->fGemSlots[handle].active) {
        IODebug("setGuCFirmware: invalid or inactive handle %u", handle);
        return kIOReturnBadArgument;
    }

    MyIntelGEMBuffer *buf = self->fGemSlots[handle].buf;
    if (!buf) {
        IODebug("setGuCFirmware: NULL buffer for handle %u", handle);
        return kIOReturnBadArgument;
    }

    if (size > buf->size) {
        IODebug("setGuCFirmware: size %u exceeds buffer size %u", size, buf->size);
        return kIOReturnBadArgument;
    }

    self->fProvider->gucGgttOffset = buf->ggttOffset;
    self->fProvider->gucSize = size;

    IODebug("setGuCFirmware: SUCCESS — gucGgttOffset=0x%X gucSize=%u", self->fProvider->gucGgttOffset,
            self->fProvider->gucSize);
    return kIOReturnSuccess;
}

/*
 * kMyVCSGetDecoderConfig — get decoder config for VideoToolbox
 *
 * Returns decoder configuration in a format suitable for
 * VTRegisterSupplementalVideoDecoderIfAvailable().
 *
 * scalarOutput[0] = codecType (0=H264, 1=HEVC, 2=VP9, 3=AV1)
 * scalarOutput[1] = profile (e.g., 100 for H264 High, 1 for HEVC Main)
 * scalarOutput[2] = level (e.g., 51 for Level 5.1)
 * scalarOutput[3] = maxWidth
 * scalarOutput[1] = maxHeight
 * scalarOutput[2] = maxFrameSize (bytes)
 * scalarOutput[3] = supportedFlags (bitfield)
 * scalarOutput[4] = maxFrameRate (fps * 100)
 * scalarOutput[4] = supportedProfiles (bitfield)
 * scalarOutput[5] = supportedLevels (bitfield)
 * scalarOutput[6] = maxDecodeResolution (width << 16 | height)
 * scalarOutput[7] = maxFramesInFlight
 * scalarOutput[8] = supportedColorSpaces (bitfield)
 * scalarOutput[9] = vendorSpecific (0 = Intel)
 */
IOReturn MyIntelVCSClient::getDecoderConfig(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        return kIOReturnNotReady;
    }

    if (args->scalarOutputCount < 10) {
        return kIOReturnBadArgument;
    }

    /* L3 hard-block removed: advertise all codecs supported by VCS ring.
       VCS0/VCS2 rings handle all codecs via MFX command stream.
       HEVC/VP9/AV1 decode via pure VCS is proven working (see WORK_MEMORY.md).
       Advertisement now reflects actual HW capability, not artificial gate. */
    // codecType bitmask: H264=1, HEVC=2, VP9=3
    args->scalarOutput[0] = 0x00000007;           // codecType bitmask: H264+HEVC+VP9
    // profile: H264 High = 100, HEVC Main10 = 16, VP9 Profile 0 = 5
    args->scalarOutput[1] = 0x00000064;           // profile: H264 High = 100 (also covers HEVC Main10)
    args->scalarOutput[2] = 0x00000033;           // level: 5.1
    args->scalarOutput[3] = 8192;                 // maxWidth
    args->scalarOutput[4] = 8192;                 // maxHeight
    args->scalarOutput[5] = 0x00000003;           // supportedFlags: realtime=1, VP9=bit1
    args->scalarOutput[6] = 6000;                 // maxFrameRate (60fps * 100)
    // supportedProfiles: bit0=H264, bit1=HEVC, bit2=VP9
    args->scalarOutput[7] = 0x00000007;           // supportedProfiles: H264+HEVC+VP9
    args->scalarOutput[8] = (8192u << 16) | 8192u;// maxDecodeResolution
    args->scalarOutput[9] = 8;                    // maxFramesInFlight
    // supportedColorSpaces: BT.601/709/2020/P3 + extended
    args->scalarOutput[10] = 0x0000000F;          // supportedColorSpaces: BT.601/709/2020/P3
    args->scalarOutput[11] = 0x80860001;         // vendorSpecific: Intel + ver 1

    args->scalarOutputCount = 12;

    IODebug("getDecoderConfig: advertised ALL codecs (H264+HEVC+VP9) via VCS ring — L3 hard-block removed");
    return kIOReturnSuccess;
}

/* Phase A — media session contract (selectors 22-25), VCS0 only */
IOReturn MyIntelVCSClient::sessionBegin(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        return kIOReturnNotReady;
    }
    if (!args || args->scalarInputCount < 4) {
        return kIOReturnBadArgument;
    }

    uint32_t codec = (uint32_t)args->scalarInput[0];
    uint32_t width = (uint32_t)args->scalarInput[1];
    uint32_t height = (uint32_t)args->scalarInput[2];
    uint32_t format = (uint32_t)args->scalarInput[3];

    /* L3 hard-block removed: media session API now supports all codecs
     * (H264/HEVC/VP9) via VCS ring — same as getDecoderConfig advertisement. */
    if (codec != MYVCS_CODEC_H264 && codec != MYVCS_CODEC_HEVC && codec != MYVCS_CODEC_VP9) {
        IODebug("sessionBegin: codec %u unsupported (only H264/HEVC/VP9 supported)", codec);
        return kIOReturnUnsupported;
    }
    if (width < 16 || height < 16 || width > 8192 || height > 8192 || (width % 16) != 0 || (height % 16) != 0) {
        return kIOReturnBadArgument;
    }
    if (format != MYVCS_SURF_FMT_NV12 && format != MYVCS_SURF_FMT_P010) {
        return kIOReturnBadArgument;
    }

    for (int i = 0; i < VCS_SESSION_MAX; i++) {
        if (self->fSessions[i].active) {
            continue;
        }
        VCSMediaSession *s = &self->fSessions[i];
        s->active = true;
        s->codec = codec;
        s->width = width;
        s->height = height;
        s->format = format;
        s->fence = 0;
        args->scalarOutput[0] = (uint64_t)(i + 1);
        args->scalarOutputCount = 1;
        IODebug("sessionBegin: id=%d codec=%u %ux%u fmt=%u", i + 1, codec, width, height, format);
        return kIOReturnSuccess;
    }
    return kIOReturnNoSpace;
}

IOReturn MyIntelVCSClient::sessionSubmit(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        return kIOReturnNotReady;
    }
    if (!args || args->scalarInputCount < 4) {
        return kIOReturnBadArgument;
    }

    uint32_t sessionId = (uint32_t)args->scalarInput[0];
    uint32_t srcHandle = (uint32_t)args->scalarInput[1];
    uint32_t dstHandle = (uint32_t)args->scalarInput[2];

    if (sessionId < 1 || sessionId > VCS_SESSION_MAX) {
        return kIOReturnBadArgument;
    }
    VCSMediaSession *s = &self->fSessions[sessionId - 1];
    if (!s->active) {
        return kIOReturnBadArgument;
    }

    /* src/dst handles are not dereferenced by the submission path (it copies
     * caller dwords and identity-maps all GEM slots), so they are carried for
     * future scheduling/accounting only — same trust model as selector 6. */
    (void)srcHandle;
    (void)dstHandle;

    uint32_t fence = 0;
    IOReturn kr = self->submitDwordsToRing(args->structureInput, args->structureInputSize,
                                           self->fProvider->getVCSRing(), &fence);
    if (kr != kIOReturnSuccess) {
        return kr;
    }

    s->fence = fence;
    args->scalarOutput[0] = fence;
    args->scalarOutputCount = 1;
    return kIOReturnSuccess;
}

IOReturn MyIntelVCSClient::sessionWait(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self || !self->fProvider) {
        return kIOReturnNotReady;
    }
    if (!args || args->scalarInputCount < 3) {
        return kIOReturnBadArgument;
    }

    uint32_t sessionId = (uint32_t)args->scalarInput[0];
    uint32_t fence = (uint32_t)args->scalarInput[1];
    uint32_t timeoutMs = (uint32_t)args->scalarInput[2];

    if (sessionId < 1 || sessionId > VCS_SESSION_MAX) {
        return kIOReturnBadArgument;
    }
    VCSMediaSession *s = &self->fSessions[sessionId - 1];
    if (!s->active) {
        return kIOReturnBadArgument;
    }
    if (fence == 0 || (int32_t)(fence - s->fence) > 0) {
        return kIOReturnBadArgument;
    }

    uint32_t head = 0;
    IOReturn kr = self->waitRingDrain(self->fProvider->getVCSRing(), timeoutMs, &head);
    if (kr == kIOReturnNotReady) {
        return kr;
    }

    /* Read back the hardware fence value from the GGTT-mapped HWSP seqno slot.
     * After ring drain, the MI_FLUSH_DW Post-Sync Write should have stored
     * the fence sequence (fFenceSerial) into the HWSP slot at offset 0x80.
     * If the value does not match the expected fence, treat as timeout. */
    uint32_t actualFence = 0;
    MyIntelRing *ring = self->fProvider->getVCSRing();
    if (ring && ring->hwspVaddr) {
        actualFence = ring->hwspVaddr[HWS_SEQNO_DWORD];
    }
    if (kr == kIOReturnSuccess && (int32_t)(actualFence - fence) < 0) {
        args->scalarOutput[0] = MYVCS_SESSION_TIMEOUT;
        args->scalarOutput[1] = head;
        args->scalarOutputCount = 2;
        return kIOReturnSuccess;
    }

    /* timeout is a result, not an error — the call itself was valid */
    args->scalarOutput[0] = (kr == kIOReturnSuccess) ? MYVCS_SESSION_DONE : MYVCS_SESSION_TIMEOUT;
    args->scalarOutput[1] = head;
    args->scalarOutputCount = 2;
    return kIOReturnSuccess;
}

IOReturn MyIntelVCSClient::sessionEnd(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    MyIntelVCSClient *self = OSDynamicCast(MyIntelVCSClient, target);
    if (!self) {
        return kIOReturnNotReady;
    }
    if (!args || args->scalarInputCount < 1) {
        return kIOReturnBadArgument;
    }

    uint32_t sessionId = (uint32_t)args->scalarInput[0];
    if (sessionId < 1 || sessionId > VCS_SESSION_MAX) {
        return kIOReturnBadArgument;
    }
    VCSMediaSession *s = &self->fSessions[sessionId - 1];
    if (!s->active) {
        return kIOReturnBadArgument;
    }
    memset(s, 0, sizeof(*s));
    return kIOReturnSuccess;
}
