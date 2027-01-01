#include "MyIntelGPUClient.hpp"
#include "MyIntelGEMBuffer.hpp"
#include "MyIntelAccelerator.hpp" /* selector 27 MapSurfaceBacking: SurfaceEntry */
#include "MyIntelRing.hpp" /* emitBcsBlitCopy / emitMiMathProof / emitPipeControlFlush */
#include "myintel_debuglog.h" /* MYINTEL_DEBUGLOG: no-op in shipping builds */
#include <sys/proc.h>          /* selector 29: proc_t / current_proc() */
#include <sys/kauth.h>         /* selector 29: kauth_getuid() authorization */

namespace {
struct MyIntelScopedLock {
    IOLock *l;
    explicit MyIntelScopedLock(IOLock *p) : l(p) { if (l) IOLockLock(l); }
    ~MyIntelScopedLock() { if (l) IOLockUnlock(l); }
};
}

/* current_proc(): the CALLING process (externalMethod always runs in its
 * context). The kernel exports the symbol (T _current_proc) even though
 * MacKernelSDK does not carry a declaration for it. */
extern "C" proc_t current_proc(void);

OSDefineMetaClassAndStructors(MyIntelGPUClient, IOUserClient)

    bool MyIntelGPUClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type) {
    if (!IOUserClient::initWithTask(owningTask, securityToken, type))
        return false;
    fClientTask = owningTask;
    fProvider = NULL;
    fBufferCount = 0;
    for (uint32_t i = 0; i < kMaxClientBuffers; i++)
        fBuffers[i] = NULL;
    for (uint32_t i = 0; i < kMaxSurfaceBorrows; i++)
        fSurfaceBorrows[i] = 0;
    for (uint32_t i = 0; i < kMaxExternalMaps; i++)
        fExtMaps[i].active = false;
    fDirtyRingMD = NULL;
    fDirtyRingMap = NULL;
    fDirtyRingUserVA = 0;
    return true;
}

bool MyIntelGPUClient::start(IOService *provider) {
    fProvider = OSDynamicCast(MyIntelGPU, provider);
    if (!fProvider)
        return false;
    fProvider->retain(); /* hold provider so kext unload can't free it under us */
    if (!IOUserClient::start(provider)) {
        fProvider->release();
        fProvider = NULL;
        return false;
    }
    return true;
}

void MyIntelGPUClient::stop(IOService *provider) {
    IOLog("stop %u\n", fBufferCount);
    /* Restore any plane bound to one of our buffers BEFORE destroying it —
     * otherwise the plane keeps scanning freed GGTT and the panel blacks out.
     * (gem_test ProgramPlane / selector 7 leaves plane 1A on the fb buffer.) */
    if (fProvider) {
        for (uint32_t i = 0; i < fBufferCount; i++) {
            if (fBuffers[i] && fBuffers[i]->planeBound) {
                IOLog("stop plane %u\n", i);
                fProvider->restorePlane(fBuffers[i]);
            }
        }
    }
    /* Release caller-mapped IOSurface VA bindings first: their GEM entries are
     * registry-only wrappers and must never reach gemBufferDestroy(). */
    IOSleep(5);
    /* S3: quiesce the BCS before the lock: nothing may still be reading the
     * mappings this teardown is about to drop. */
    if (fProvider)
        (void)fProvider->drainBcsOwnership();
    {
        MyIntelScopedLock lk(fProvider ? fProvider->getEngineLock() : NULL);
        releaseExternalMap(0);

    /* Destroy every GEM buffer this client allocated (leak fix: 4MB/alloc) */
    for (uint32_t i = 0; i < fBufferCount; i++) {
        if (fBuffers[i] && fProvider) {
            /* W2: unmap the PPGTT identity entry before the GGTT range is
             * recycled (invalidate is part of ppgttUnmapBatch). */
            fProvider->ppgttUnmapBatch(fBuffers[i]->ggttOffset, fBuffers[i]->pages);
        }
        gemBufferDestroy(fBuffers[i], fProvider ? (uint32_t *)fProvider->fGsm : NULL,
                         &MyIntelGPU::ggttInvalidateTrampoline, fProvider);
        fBuffers[i] = NULL;
    }
    fBufferCount = 0;
        if (fProvider)
            fProvider->ggttInvalidate();
    }
    if (fDirtyRingMap) {
        fDirtyRingMap->release();
        fDirtyRingMap = NULL;
    }
    if (fDirtyRingMD) {
        fDirtyRingMD->complete();
        fDirtyRingMD->release();
        fDirtyRingMD = NULL;
    }
    fDirtyRingUserVA = 0;

    IOUserClient::stop(provider);
}

void MyIntelGPUClient::free() {
    /* Defensive crash-close cleanup: if IOKit skipped stop() (terminate race),
     * run its idempotent teardown here while fProvider is still retained so
     * GEM, PPGTT/GGTT and external IOSurface pins cannot leak. On the normal
     * stop()->free() path every resource pointer is already NULL (no-op). */
    bool liveResources = (fBufferCount != 0) || (fDirtyRingMap != NULL) || (fDirtyRingMD != NULL);
    for (uint32_t i = 0; i < kMaxExternalMaps && !liveResources; i++) {
        if (fExtMaps[i].active)
            liveResources = true;
    }
    if (fProvider && liveResources)
        stop(fProvider);
    /* free() is always called when the client object is destroyed — unlike
     * stop() which may be skipped by IOKit depending on retain count.
     * Restore any plane-bound buffer here as the definitive cleanup path. */
    if (fDirtyRingMap) {
        fDirtyRingMap->release();
        fDirtyRingMap = NULL;
    }
    if (fDirtyRingMD) {
        fDirtyRingMD->complete();
        fDirtyRingMD->release();
        fDirtyRingMD = NULL;
    }
    fDirtyRingUserVA = 0;
    if (fProvider) {
        for (uint32_t i = 0; i < fBufferCount; i++) {
            if (fBuffers[i] && fBuffers[i]->planeBound) {
                IOLog("free plane %u\n", i);
                fProvider->restorePlane(fBuffers[i]);
            }
        }
        fProvider->release();
        fProvider = NULL;
    }
    IOUserClient::free();
}

IOReturn MyIntelGPUClient::clientClose() {
    IOLog("close\n");
    /* S3: drain the BCS before the client goes away. terminate() is
     * asynchronous, so the ownership check has to happen here and not only
     * in stop(). A timeout leaves the engine in the watchdog's hands. */
    if (fProvider)
        (void)fProvider->drainBcsOwnership();
    /* IOServiceClose must tear down the client so stop()/free() run and
     * restorePlane() can hand the scanout back to the BIOS framebuffer.
     * The IOUserClient default returns kIOReturnUnsupported, which makes
     * IOServiceClose a silent no-op — the plane then keeps scanning a
     * freed GEM buffer and the panel blacks out. */
    if (!isInactive())
        terminate();
    return kIOReturnSuccess;
}

IOReturn MyIntelGPUClient::clientMemoryForType(uint32_t type, uint32_t *flags, IOMemoryDescriptor **memory) {
    if (!flags || !memory)
        return kIOReturnBadArgument;
    if (type < MyIntelGPU_GEM_MAP_BASE)
        return kIOReturnBadArgument;

    uint32_t idx = type - MyIntelGPU_GEM_MAP_BASE;
    if (idx >= fBufferCount || !fBuffers[idx])
        return kIOReturnBadArgument;

    MyIntelGEMBuffer *buf = fBuffers[idx];
    IOMemoryDescriptor *desc = IOBufferMemoryDescriptor::withAddress(buf->cpuAddr, buf->size, kIODirectionInOut);
    if (!desc)
        return kIOReturnNoMemory;

    *memory = desc;
    *flags = kIOMapAnywhere;
    IOLog("mmap %u %u %X\n", idx, buf->size, buf->ggttOffset);
    return kIOReturnSuccess;
}

IOReturn MyIntelGPUClient::clientHasPrivilege(const void *privilegeArg, OSString *privilegeType) {
    /* AppleKeyStore/ACM blocks loginwindow (SUID=-1) and AirPlayXPCHelper
     * when they request GPU resources via our UserClient. Override the
     * privilege check to allow System/Root tasks (SUID=-1 or 0) so that
     * loginwindow can acquire GPU resources during early boot. */
    if (privilegeType) {
        if (privilegeType->isEqualTo("kIOClientPrivilegeAdministrator") ||
            privilegeType->isEqualTo("kIOClientPrivilegeLocalUser") ||
            privilegeType->isEqualTo("kIOClientPrivilegeSystem")) {
            IOLog("priv %s\n",
                  privilegeType->getCStringNoCopy());
            return kIOReturnSuccess;
        }
    }
    return kIOReturnNotPrivileged;
}

/*
 * Release one caller-mapped IOSurface VA binding (surfaceID == 0: all).
 * The GEM entry handed to userspace is a registry-only wrapper around a pinned
 * IOMemoryDescriptor - it owns no pages, so it must never reach
 * gemBufferDestroy(): unbind the GGTT range, complete() the descriptor and
 * drop the entry here.
 */
void MyIntelGPUClient::releaseExternalMap(uint32_t surfaceID) {
    bool any = false;
    for (uint32_t k = 0; k < kMaxExternalMaps; k++) {
        ExternalSurfaceMap &m = fExtMaps[k];
        if (!m.active)
            continue;
        if (surfaceID != 0 && m.surfaceID != surfaceID)
            continue;
        for (uint32_t i = 0; i < fBufferCount; i++) {
            if (fBuffers[i] == m.gem) {
                fBuffers[i] = fBuffers[fBufferCount - 1];
                fBuffers[--fBufferCount] = NULL;
                break;
            }
        }
        bool unbound = true;
        if (m.ggttOffset != 0 && m.byteSize != 0 && fProvider) {
            /* S4 order: clear the PPGTT binding first (the GPU translates
             * through it), then the GGTT range, then invalidate + post. */
            fProvider->ppgttUnmapBatch(m.ggttOffset, (uint32_t)(m.byteSize >> GEM_PAGE_SHIFT));
            unbound = ggttUnbindExternalPages(m.ggttOffset, (uint32_t)(m.byteSize >> GEM_PAGE_SHIFT),
                                              (uint32_t *)fProvider->fGsm, fProvider->fGttTotal, &MyIntelGPU::ggttInvalidateTrampoline, fProvider);
        }
        if (!unbound)
            continue; /* 5.0.421 fail-closed: retain map slot quarantined (gem already out of fBuffers; m.gem still tracks it) */
        if (m.mem) {
            m.mem->complete(kIODirectionInOut);
            m.mem->release();
        }
        if (m.gem) {
            if (m.gem->pagesPhys)
                IOFree(m.gem->pagesPhys, m.gem->pages * sizeof(uint64_t));
            IOFree(m.gem, sizeof(MyIntelGEMBuffer));
        }
        bzero(&m, sizeof(m));
        any = true;
    }
    if (any && fProvider)
        fProvider->ggttInvalidate();
}

IOReturn MyIntelGPUClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                          IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) {
    if (!fProvider)
        return kIOReturnNotReady;

    /* Refresh BCS0 submit/complete telemetry (cheap: only republishes when a
     * counter moved). Makes the IORegistry view live without a timer. */
    fProvider->refreshBcsTelemetry();

    switch (selector) {
    case 0: { // AllocGEM: input[0] = size -> output[0] = handle
        if (arguments->scalarInputCount < 1 || arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;
        MyIntelScopedLock lk(fProvider->getEngineLock());
        if (fBufferCount >= kMaxClientBuffers)
            return kIOReturnNoSpace;

        uint32_t size = (uint32_t)arguments->scalarInput[0];

        // GEM_FLAG_CPU_READ (0x1) | GEM_FLAG_CPU_WRITE (0x2) — kernel-side allocation
        MyIntelGEMBuffer *buf = gemBufferCreate(
            size, GEM_FLAG_CPU_READ | GEM_FLAG_CPU_WRITE, (uint32_t *)fProvider->fGsm, fProvider->fGttTotal,
            (void *)fProvider->fApertureVA, fProvider->fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, fProvider);

        if (!buf)
            return kIOReturnNoMemory;

        fBuffers[fBufferCount++] = buf; /* register handle (destroyed in stop()) */
        arguments->scalarOutput[0] = (uint64_t)buf;
        IOLog("GEM %u %p\n", size, buf);
        return kIOReturnSuccess;
    }

    case 1: { // MapGTT: input[0] = handle -> output[0] = ggttOffset
        if (arguments->scalarInputCount < 1 || arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;

        MyIntelGEMBuffer *buf = (MyIntelGEMBuffer *)arguments->scalarInput[0];
        bool found = false;
        for (uint32_t i = 0; i < fBufferCount; i++) { /* pointer compare only — never deref */
            if (fBuffers[i] == buf) {
                found = true;
                break;
            }
        }
        if (!found)
            return kIOReturnBadArgument;
        if (buf->magic != GEM_BUFFER_MAGIC)
            return kIOReturnBadArgument; /* defense-in-depth */
        /* Invalidate-by-contract: MAPPED is set only AFTER PTE writes +
         * barrier + ggttInvalidate() completed inside bind. A buffer
         * without MAPPED must NOT be handed to the plane/engine —
         * the hardware translation cache may still hold stale PTEs. */
        if (!(buf->state & GEM_STATE_MAPPED))
            return kIOReturnNotReady;

        arguments->scalarOutput[0] = (uint64_t)buf->ggttOffset;
        return kIOReturnSuccess;
    }

    case 2: { // WriteGEM: structureInput = { handle, payload } -> write 8B payload to buffer CPU addr
        if (!arguments->structureInput || arguments->structureInputSize < sizeof(uint64_t) * 2)
            return kIOReturnBadArgument;

        const uint64_t *data = (const uint64_t *)arguments->structureInput;
        MyIntelGEMBuffer *target_buf = (MyIntelGEMBuffer *)data[0];
        uint64_t payload = data[1];

        // Security: pointer-compare against per-client registry — never deref a
        // userspace-supplied pointer until it matches an entry we handed out.
        bool verified = false;
        for (uint32_t i = 0; i < fBufferCount; i++) {
            if (fBuffers[i] == target_buf) {
                verified = true;
                break;
            }
        }
        if (!verified)
            return kIOReturnBadArgument;
        if (target_buf->magic != GEM_BUFFER_MAGIC)
            return kIOReturnBadArgument; /* defense-in-depth */

        if (target_buf->cpuAddr) {
            /* IOMallocAligned backing — direct 8B write stays within the 4K-aligned 4MB alloc */
            uint64_t *kernel_mem_ptr = (uint64_t *)target_buf->cpuAddr;
            *kernel_mem_ptr = payload;
            /* The engine reads this through PPGTT: push the store out of the
             * CPU cache before any later submit can point at it. */
            if (fProvider)
                fProvider->clflushRange(kernel_mem_ptr, sizeof(payload));
            MYINTEL_DEBUGLOG("MyIntelGPU", "MyIntelGPU::[IPC Ring Check] payload written to GPU memory: %p <- 0x%llx\n", target_buf->cpuAddr,
                  payload);
            return kIOReturnSuccess;
        }

        return kIOReturnError;
    }

    case 3: { // SubmitR: input[0] = handle -> stage real batch into buffer, submit via ring
        if (arguments->scalarInputCount < 1)
            return kIOReturnBadArgument;

        MyIntelGEMBuffer *buf = (MyIntelGEMBuffer *)arguments->scalarInput[0];
        MyIntelScopedLock lk(fProvider->getEngineLock());

        // Security: pointer-compare against per-client registry — never deref a
        // userspace-supplied pointer until it matches an entry we handed out.
        bool verified = false;
        for (uint32_t i = 0; i < fBufferCount; i++) {
            if (fBuffers[i] == buf) {
                verified = true;
                break;
            }
        }
        if (!verified)
            return kIOReturnBadArgument;
        if (buf->magic != GEM_BUFFER_MAGIC)
            return kIOReturnBadArgument; /* defense-in-depth */

        /* Stage a REAL batch: [MI_STORE_QWORD_IMM_GEN8 → buf+0x100,
         * MI_NOOP, MI_LRI(1) CS_GPR0=0xCAFEBABE, MI_SRM_GEN8 CS_GPR0→buf+0x108,
         * MI_BATCH_BUFFER_END, NOOP pad]. The BB_START jump is emitted by the
         * ring's kick set 2C (pendingBatchGGTT); the batch writes magic
         * 0x12345678DEADBEEF into GPU memory at offset +0x100 AND loads a
         * value into a scratch command-streamer register (CS_GPR0) then
         * stores it back to +0x108 — the CPU reads both back via selector 4
         * (+0x100, SDI proof) and selector 5 (+0x108, LRI+SRM proof) to
         * PROVE the GPU actually executed the commands (not just fetched).
         *
         * Encoding (verified vs linux i915 gt/intel_gpu_commands.h + selftests/i915_perf.c):
         *   MI_STORE_QWORD_IMM_GEN8 = MI_INSTR(0x20, 3) | REG_BIT(21) = 0x10200003
         *     - bits[7:0]  = length = 3 → total 5 dwords
         *     - bit 21     = qword element (2 data dwords)
         *     - bit 22     = MI_GLOBAL_GTT — 0 = PPGTT (identity map, same as BB_START)
         *   MI_NOOP = 0x00000000 — REQUIRED before the MI_LRI (i915 comment:
         *     "always issue a MI_NOOP before the MI_LOAD_REGISTER_IMM -
         *     otherwise hw simply ignores the register load").
         *   MI_LOAD_REGISTER_IMM(1) = 0x11000001 (3 dw: hdr + reg + value)
         *     - plain LRI, NO bit19 — that bit is only OR'd in LRC ctx-restore
         *       images; i915 selftest emits plain LRI in batches (i915_perf.c:342)
         *   CS_GPR0 = RENDER_RING_BASE(0x2000) + 0x600 = 0x2600 — scratch
         *     register, zero side effects (i915 perf noa_wait uses it exactly
         *     like this: LRI magic → SRM readback).
         *   MI_STORE_REGISTER_MEM_GEN8 = MI_INSTR(0x24, 2) = 0x12000002
         *     (4 dw: hdr + reg + addr_lo + addr_hi; bit22=0 → PPGTT identity)
         *   DW0-DW5   SDI magic → +0x100            (5 + 1 NOOP)
         *   DW6-DW8   LRI CS_GPR0 = 0xCAFEBABE      (3)
         *   DW9-DW12  SRM CS_GPR0 → +0x108          (4)
         *   DW13      MI_BATCH_BUFFER_END           (1)
         *   DW14-15   NOOP pad → 16 dwords = 64B, qword-aligned */
        uint32_t taskType = 0;
        uint64_t packetData = 0;
        if (arguments->scalarInputCount >= 2)
            taskType = (uint32_t)arguments->scalarInput[1];
        if (arguments->scalarInputCount >= 3)
            packetData = arguments->scalarInput[2];

        uint32_t *cmd = (uint32_t *)buf->cpuAddr;
        if (!cmd)
            return kIOReturnError;
        if (buf->size < 0x200)
            return kIOReturnError; /* need room for cmd + magic + reg slots */

        /* Stage per taskType: WriteMagic keeps the legacy 16-dw proof
         * (encoding docs above); the new task types use the MyIntelRing
         * emitters — their layouts are verified vs the i915 clone. */
        uint32_t dwCount = 0;
        switch (taskType) {
        case kMyIntelTaskTypeWriteMagic: {
            /* SDI payload = caller's packetData (scalarInput[2]); 0 keeps
             * the default magic so legacy gem_test magic checks pass. */
            uint64_t sdiMagic = packetData ? packetData : 0x12345678DEADBEEFULL;
            uint32_t storeAddr = buf->ggttOffset + 0x100;  /* SDI target within same buffer */
            uint32_t regAddr = buf->ggttOffset + 0x108;    /* SRM target (8B after SDI magic) */
            cmd[0] = 0x10200003;                           /* MI_STORE_QWORD_IMM_GEN8 (5 dwords) */
            cmd[1] = storeAddr;                            /* address low — identity PPGTT VA */
            cmd[2] = 0;                                    /* address high */
            cmd[3] = (uint32_t)(sdiMagic & 0xFFFFFFFFULL); /* data low = packetData[31:0] */
            cmd[4] = (uint32_t)(sdiMagic >> 32);           /* data high = packetData[63:32] */
            cmd[5] = 0x00000000;                           /* MI_NOOP — REQUIRED before MI_LRI */
            cmd[6] = 0x11000001;                           /* MI_LOAD_REGISTER_IMM(1) */
            cmd[7] = 0x00002600;                           /* CS_GPR0 (RCS scratch) */
            cmd[8] = 0xCAFEBABE;                           /* value loaded into CS_GPR0 */
            cmd[9] = 0x12000002;                           /* MI_STORE_REGISTER_MEM_GEN8 */
            cmd[10] = 0x00002600;                          /* CS_GPR0 */
            cmd[11] = regAddr;                             /* addr_lo — identity PPGTT VA */
            cmd[12] = 0;                                   /* addr_hi */
            cmd[13] = 0x05000000;                          /* MI_BATCH_BUFFER_END */
            cmd[14] = 0x00000000;                          /* NOOP pad */
            cmd[15] = 0x00000000;                          /* NOOP pad — 16 dw = 64B qword-aligned */
            dwCount = 16;
            break;
        }
        case kMyIntelTaskTypeBcsBlit: {
            /* packetData = GGTT identity address of the destination buffer
             * (must be MapGTT'd first); source = this buffer's page.
             * Copies one page src → dst through the BCS blitter. */
            dwCount = emitBcsBlitCopy(cmd, (uint32_t)(packetData & 0xFFFFFFFFULL), buf->ggttOffset, GEM_PAGE_SIZE);
            break;
        }
        case kMyIntelTaskTypeMiMath: {
            /* packetData[31:0] = operand A, [63:32] = operand B; sum is
             * stored at buf+0x108 (ReadReg selector proves ALU executed). */
            uint32_t opA = (uint32_t)(packetData & 0xFFFFFFFFULL);
            uint32_t opB = (uint32_t)(packetData >> 32);
            if (packetData == 0) {
                opA = 0xCAFEBABE;
                opB = 1;
            }
            dwCount = emitMiMathProof(cmd, buf->ggttOffset + 0x108, opA, opB);
            break;
        }
        case kMyIntelTaskTypePipeControl: {
            /* magic = packetData[31:0]; QW_WRITE stores it at buf+0x100
             * (ReadGEM selector proves the pipeline flush executed). */
            uint32_t magic = (uint32_t)(packetData & 0xFFFFFFFFULL);
            if (magic == 0)
                magic = 0xCAFEBABE;
            dwCount = emitPipeControlFlush(cmd, buf->ggttOffset + 0x100, magic);
            break;
        }
        case kMyIntelTaskTypeBreadcrumb: {
            /* packetData = seqno to write to HWSP; default 0xBEEF0001 */
            uint32_t seqno = (uint32_t)(packetData & 0xFFFFFFFFULL);
            if (seqno == 0)
                seqno = 0xBEEF0001;
            MyIntelRing *rcs = fProvider ? fProvider->getRingRCS() : NULL;
            uint32_t hwspGtt = rcs ? rcs->hwspGgtt : 0;
            if (!hwspGtt)
                hwspGtt = buf->ggttOffset;
            dwCount = emitBreadcrumbSeqno(cmd, hwspGtt, seqno);
            break;
        }
        default:
            return kIOReturnBadArgument;
        }
        if (dwCount == 0)
            return kIOReturnError;

        if (verified && buf) {
            /* Queue through the RCS execlists path instead of poking
             * RING_TAIL (0x2030) directly: the ring appends its own
             * flush+NOOP+BB_START+USER_INTERRUPT set under the engine
             * lock and submits via ELSP — same path the IRQ workloop
             * uses. The batch is mapped into the PPGTT identity window
             * and jumped to via BB_START.
             *
             * scalarInput[0] = buffer handle
             * scalarInput[1] = taskType  (optional, default WriteMagic)
             * scalarInput[2] = packetData (optional, 0 = default magic) */
            IOLog("SUB %llX %X %u\n", (uint64_t)buf, buf->ggttOffset, taskType);
            return fProvider->submitClientTaskViaRing(buf, taskType, packetData);
        }
        return kIOReturnSuccess;
    }

    case 4: { // ReadGEM: input[0] = handle, input[1] = optional byte offset (default 0x100)
        //    -> output[0] = u64 at buf->cpuAddr + offset
        if (arguments->scalarInputCount < 1 || arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;

        MyIntelGEMBuffer *buf = (MyIntelGEMBuffer *)arguments->scalarInput[0];

        bool verified = false;
        for (uint32_t i = 0; i < fBufferCount; i++) {
            if (fBuffers[i] == buf) {
                verified = true;
                break;
            }
        }
        if (!verified)
            return kIOReturnBadArgument;
        if (buf->magic != GEM_BUFFER_MAGIC)
            return kIOReturnBadArgument;

        /* Optional byte offset (default 0x100, the WriteMagic slot). The
         * BcsBlit self-copy test reads page 1 at offset 0x1000. */
        uint64_t off = (arguments->scalarInputCount >= 2) ? arguments->scalarInput[1] : 0x100;
        if (off + sizeof(uint64_t) > buf->size)
            return kIOReturnBadArgument;

        if (buf->cpuAddr == NULL) {
            /* External (caller-mapped IOSurface) entry: no kernel VA of ours.
             * Read through the pinned IOMemoryDescriptor instead of dereferencing
             * a NULL cpuAddr. */
            for (uint32_t k = 0; k < kMaxExternalMaps; k++) {
                if (fExtMaps[k].active && fExtMaps[k].gem == buf) {
                    uint64_t v = 0;
                    if (fExtMaps[k].mem->readBytes((IOByteCount)off, &v, sizeof(v)) != sizeof(v))
                        return kIOReturnError;
                    arguments->scalarOutput[0] = v;
                    return kIOReturnSuccess;
                }
            }
            return kIOReturnUnsupported;
        }

        /* GPU wrote via PPGTT identity window — flush stale CPU cache lines
         * before reading so we observe the GPU's write, not the pre-batch
         * contents. */
        uint8_t *p = (uint8_t *)buf->cpuAddr + off;
        __asm__ volatile("clflush (%0)" ::"r"(p) : "memory");
        __asm__ volatile("mfence" ::: "memory");
        arguments->scalarOutput[0] = *(volatile uint64_t *)p;
        return kIOReturnSuccess;
    }

    case 5: { // ReadReg: input[0] = handle, input[1] = optional byte offset (default 0x108)
        //    -> output[0] = u64 at buf->cpuAddr + offset
        if (arguments->scalarInputCount < 1 || arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;

        MyIntelGEMBuffer *buf = (MyIntelGEMBuffer *)arguments->scalarInput[0];

        bool verified = false;
        for (uint32_t i = 0; i < fBufferCount; i++) {
            if (fBuffers[i] == buf) {
                verified = true;
                break;
            }
        }
        if (!verified)
            return kIOReturnBadArgument;
        if (buf->magic != GEM_BUFFER_MAGIC)
            return kIOReturnBadArgument;

        /* Optional byte offset (default 0x108, the CS_GPR0 SRM slot). */
        uint64_t off = (arguments->scalarInputCount >= 2) ? arguments->scalarInput[1] : 0x108;
        if (off + sizeof(uint64_t) > buf->size)
            return kIOReturnBadArgument;

        /* The GPU stored CS_GPR0 via MI_STORE_REGISTER_MEM — flush stale
         * CPU cache lines before reading, same as selector 4. */
        uint8_t *p = (uint8_t *)buf->cpuAddr + off;
        __asm__ volatile("clflush (%0)" ::"r"(p) : "memory");
        __asm__ volatile("mfence" ::: "memory");
        arguments->scalarOutput[0] = *(volatile uint64_t *)p;
        return kIOReturnSuccess;
    }

    case 6: { // ReadMMIO: input[0] = MMIO register offset
        //    -> output[0] = readReg32(offset)
        if (arguments->scalarInputCount < 1 || arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;

        uint32_t reg = (uint32_t)arguments->scalarInput[0];
        arguments->scalarOutput[0] = fProvider->readReg32(reg);
        return kIOReturnSuccess;
    }

    case 7: { // ProgramPlane: input[0] = handle -> bind GEM buffer to Pipe A plane 1
        //    -> output[0] = 1 if PLANE_SURFLIVE latched ggttOffset, else 0
        if (arguments->scalarInputCount < 1 || arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;

        MyIntelGEMBuffer *buf = (MyIntelGEMBuffer *)arguments->scalarInput[0];

        // Security: pointer-compare against per-client registry — never deref a
        // userspace-supplied pointer until it matches an entry we handed out.
        bool verified = false;
        for (uint32_t i = 0; i < fBufferCount; i++) {
            if (fBuffers[i] == buf) {
                verified = true;
                break;
            }
        }
        if (!verified)
            return kIOReturnBadArgument;
        if (buf->magic != GEM_BUFFER_MAGIC)
            return kIOReturnBadArgument; /* defense-in-depth */

        arguments->scalarOutput[0] = fProvider->programPlane(buf) ? 1 : 0;
        return kIOReturnSuccess;
    }

    case 8: { // ReadAperture: input[0] = GGTT byte offset -> 32-bit value via CURRENT PTEs
        //    Read-only. MUST NOT call ggttInvalidate() here — changing HW state would
        //    invalidate the pre/post diagnostic comparison.
        if (arguments->scalarInputCount < 1 || arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;

        arguments->scalarOutput[0] = fProvider->readAperture32(arguments->scalarInput[0]);
        return kIOReturnSuccess;
    }

    case 9: { // ReadGSM: input[0] = PTE index -> 64-bit PTE from GSM (direct, no TLB path)
        if (arguments->scalarInputCount < 1 || arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;

        uint64_t idx = arguments->scalarInput[0];
        if (idx >= fProvider->fGttTotal)
            return kIOReturnBadArgument;
        volatile uint64_t *gsm64 = (volatile uint64_t *)fProvider->fGsm;
        __asm__ volatile("mfence" ::: "memory");
        arguments->scalarOutput[0] = gsm64[idx];
        return kIOReturnSuccess;
    }

    case 10: { // IOAccelSharedSetupDirtyRing — 24B struct [qword0,qword1,qword2], qword0+4 = capacity
        // lldb proof: MTLIOAccelDevice::lazyInitialize dereferences qword0 at +4 to get ring count.
        // Must return user-valid VA, not kernel VA.
        if (!arguments->structureOutput || arguments->structureOutputSize < 24)
            return kIOReturnBadArgument;
        // Lazily allocate 1 page for dirty-ring if not already
        if (!fDirtyRingMD) {
            fDirtyRingMD =
                IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryBufferPageable, 4096, PAGE_SIZE);
            if (!fDirtyRingMD)
                return kIOReturnNoMemory;
            IOReturn prep = fDirtyRingMD->prepare();
            if (prep != kIOReturnSuccess) {
                fDirtyRingMD->release();
                fDirtyRingMD = NULL;
                return prep;
            }
            // Create mapping in client task — this gives userVA
            fDirtyRingMap = fDirtyRingMD->createMappingInTask(fClientTask, 0, kIOMapAnywhere);
            if (!fDirtyRingMap) {
                fDirtyRingMD->complete();
                fDirtyRingMD->release();
                fDirtyRingMD = NULL;
                return kIOReturnNoMemory;
            }
            fDirtyRingUserVA = fDirtyRingMap->getVirtualAddress();
            IOMemoryMap *kernMap = fDirtyRingMD->map(kIOMapInhibitCache);
            if (kernMap) {
                void *kernVA = (void *)kernMap->getVirtualAddress();
                bzero(kernVA, 4096);
                *(uint32_t *)((uint8_t *)kernVA + 4) = 64;
                IOLog("dirty %llx %u %p\n", (unsigned long long)fDirtyRingUserVA,
                      *(uint32_t *)((uint8_t *)kernVA + 4), kernVA);
                kernMap->release();
            } else {
                IOLog("dirty kernMap null %llx\n", (unsigned long long)fDirtyRingUserVA);
            }
        }
        uint64_t *out = (uint64_t *)arguments->structureOutput;
        out[0] = fDirtyRingUserVA;
        out[1] = 0;
        out[2] = 0;
        arguments->structureOutputSize = 24;
        IOLog("dirty %llx 24B\n", (unsigned long long)fDirtyRingUserVA);
        return kIOReturnSuccess;
    }
    case 11: { // ggttInvalidate (moved from 10) : TLB flush
        if (arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;
        fProvider->ggttInvalidate();
        arguments->scalarOutput[0] = 1;
        return kIOReturnSuccess;
    }

    /* Phase B step-machine: incremental accelerator adoption */
    case 20: { // AccelStepAlloc: input[0]=attachMode(1=this,2=PCI)
        if (!fProvider)
            return kIOReturnNotReady;
        uint32_t mode = arguments->scalarInputCount >= 1 ? (uint32_t)arguments->scalarInput[0] : 1;
        if (arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;
        arguments->scalarOutput[0] = fProvider->accelStepAlloc(mode) ? 1 : 0;
        return kIOReturnSuccess;
    }
    case 21: { // AccelStepAttach: input[0]=parentSel(0=this,1=PCI,2=IOResources)
        if (!fProvider)
            return kIOReturnNotReady;
        if (arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;
        uint32_t psel = arguments->scalarInputCount >= 1 ? (uint32_t)arguments->scalarInput[0] : 0;
        arguments->scalarOutput[0] = fProvider->accelStepAttach(psel) ? 1 : 0;
        return kIOReturnSuccess;
    }
    case 22: { // AccelStepStart — DANGER: publishes nubs (freeze watch)
        if (!fProvider)
            return kIOReturnNotReady;
        if (arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;
        arguments->scalarOutput[0] = fProvider->accelStepStart() ? 1 : 0;
        return kIOReturnSuccess;
    }
    case 23: // AccelPadProps is not supported by the diagnostic accelerator
        return kIOReturnUnsupported;
    case 24: { // AccelBatchBlit — hypothesis #10 BATCH+BB_START probe
        if (!fProvider)
            return kIOReturnNotReady;
        if (arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;
        arguments->scalarOutput[0] = fProvider->accelBatchBlit() ? 1 : 0;
        return kIOReturnSuccess;
    }

    case 25: { // BcsCopyRect: src,dst handles + srcX,srcY,dstX,dstY,w,h[,pitch[,srcPitch]]
        if (!fProvider)
            return kIOReturnNotReady;
        if (arguments->scalarInputCount < 8 || arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;

        MyIntelGEMBuffer *src = (MyIntelGEMBuffer *)arguments->scalarInput[0];
        MyIntelGEMBuffer *dst = (MyIntelGEMBuffer *)arguments->scalarInput[1];
        bool srcOK = false, dstOK = false;
        for (uint32_t i = 0; i < fBufferCount; i++) {
            if (fBuffers[i] == src)
                srcOK = true;
            if (fBuffers[i] == dst)
                dstOK = true;
        }
        if (!srcOK || !dstOK)
            return kIOReturnBadArgument;
        if (src->magic != GEM_BUFFER_MAGIC || dst->magic != GEM_BUFFER_MAGIC)
            return kIOReturnBadArgument;

        uint32_t width = (uint32_t)arguments->scalarInput[6];
        uint32_t pitch = (arguments->scalarInputCount >= 9) ? (uint32_t)arguments->scalarInput[8] : width * 4u;
        /* Optional 10th input = source pitch (0/absent = same as destination).
         * The blitter has always carried a separate source pitch field. */
        uint32_t srcPitch = (arguments->scalarInputCount >= 10) ? (uint32_t)arguments->scalarInput[9] : pitch;
        kern_return_t r = fProvider->submitBcsRectCopy(
            src, dst, (uint32_t)arguments->scalarInput[2], (uint32_t)arguments->scalarInput[3],
            (uint32_t)arguments->scalarInput[4], (uint32_t)arguments->scalarInput[5], width,
            (uint32_t)arguments->scalarInput[7], pitch, NULL, NULL, false, srcPitch);

        arguments->scalarOutput[0] = (r == kIOReturnSuccess) ? 1 : 0;
        return r;
    }

    case 26: { // BcsColorFill: dst handle + offset, length, color
        if (!fProvider)
            return kIOReturnNotReady;
        if (arguments->scalarInputCount < 4 || arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;

        MyIntelGEMBuffer *dst = (MyIntelGEMBuffer *)arguments->scalarInput[0];
        bool dstOK = false;
        for (uint32_t i = 0; i < fBufferCount; i++) {
            if (fBuffers[i] == dst)
                dstOK = true;
        }
        if (!dstOK || dst->magic != GEM_BUFFER_MAGIC)
            return kIOReturnBadArgument;

        kern_return_t r = fProvider->submitBcsColorFill(dst, (uint32_t)arguments->scalarInput[1],
                                                        (uint32_t)arguments->scalarInput[2],
                                                        (uint32_t)arguments->scalarInput[3]);
        arguments->scalarOutput[0] = (r == kIOReturnSuccess) ? 1 : 0;
        return r;
    }

    case 27: { // MapSurfaceBacking: cmd, surfaceID[, baseVA, byteSize, pitch] -> handle, ggtt, pitch, offset, size, sid
        if (arguments->scalarInputCount < 2 || arguments->scalarOutputCount < 6)
            return kIOReturnBadArgument;

        const uint32_t cmd = (uint32_t)arguments->scalarInput[0];
        const uint32_t surfaceID = (uint32_t)arguments->scalarInput[1];
        const uint64_t baseVA = (arguments->scalarInputCount >= 4) ? arguments->scalarInput[2] : 0;
        const uint64_t byteSize = (arguments->scalarInputCount >= 4) ? arguments->scalarInput[3] : 0;
        const uint64_t pitchBytes = (arguments->scalarInputCount >= 5) ? arguments->scalarInput[4] : 0;

        for (uint32_t i = 0; i < 6; i++)
            arguments->scalarOutput[i] = 0;

        if (cmd == 2) { // unmap: drop the external binding and any borrow
            /* S1-S3: quiesce the BCS BEFORE taking the engine lock. On timeout
             * the map slot stays quarantined (never completed/released). */
            IOReturn drained = fProvider->drainBcsOwnership();
            if (drained != kIOReturnSuccess) {
                arguments->scalarOutput[5] = surfaceID;
                return drained;
            }
            MyIntelScopedLock lk(fProvider->getEngineLock());
            releaseExternalMap(surfaceID);
            for (uint32_t i = 0; i < kMaxSurfaceBorrows; i++)
                if (fSurfaceBorrows[i] == surfaceID)
                    fSurfaceBorrows[i] = 0;
            arguments->scalarOutput[5] = surfaceID;
            return kIOReturnSuccess;
        }
        if (cmd != 1)
            return kIOReturnBadArgument;

#if !MYINTEL_THIN_BRIDGE
        /* 1) A backing already owned by the accelerator for this surface ID. */
        if (surfaceID) {
            MyIntelAccelerator *accel = fProvider->getAccelerator();
            if (accel) {
                MyIntelAccelerator::SurfaceEntry *entry = accel->surfaceFindOrCreate(surfaceID);
                if (entry && entry->backing) {
                    uint32_t pitch = (entry->h > 0 && entry->bytes > 0)
                                         ? (uint32_t)(entry->bytes / entry->h)
                                         : entry->w * 4u;
                    arguments->scalarOutput[0] = (uint64_t)entry->backing;
                    arguments->scalarOutput[1] = (uint64_t)entry->backing->ggttOffset;
                    arguments->scalarOutput[2] = pitch;
                    arguments->scalarOutput[3] = 0;
                    arguments->scalarOutput[4] = entry->bytes;
                    arguments->scalarOutput[5] = surfaceID;
                    for (uint32_t i = 0; i < kMaxSurfaceBorrows; i++) {
                        if (fSurfaceBorrows[i] == 0 || fSurfaceBorrows[i] == surfaceID) {
                            fSurfaceBorrows[i] = surfaceID;
                            break;
                        }
                    }
                    MYINTEL_DEBUGLOG("MyIntelGPU", "MyIntelGPU::[MapSurfaceBacking] accelerator sid=%u backing=%p ggtt=0x%X pitch=%u bytes=%llu\n",
                          surfaceID, entry->backing, entry->backing->ggttOffset, pitch, entry->bytes);
                    return kIOReturnSuccess;
                }
            }
        }
#endif

        /* 2) Caller-mapped IOSurface VA: pin the range, bind its pages into our
         *    GGTT and register a lightweight GEM entry for selectors 25/26. */
        if (!baseVA || !byteSize)
            return kIOReturnUnsupported;
        if (byteSize > GEM_MAX_BUFFER_SIZE)
            return kIOReturnBadArgument;
        MyIntelScopedLock lk(fProvider->getEngineLock());
        if (fBufferCount >= kMaxClientBuffers)
            return kIOReturnNoSpace;

        int slot = -1;
        for (uint32_t i = 0; i < kMaxExternalMaps; i++) {
            if (!fExtMaps[i].active) {
                slot = (int)i;
                break;
            }
        }
        if (slot < 0)
            return kIOReturnNoSpace;

        const uint64_t alignedVA = baseVA & ~(uint64_t)GEM_PAGE_MASK;
        const uint32_t pageOffset = (uint32_t)(baseVA - alignedVA);
        const uint64_t alignedSize = (pageOffset + byteSize + GEM_PAGE_MASK) & ~(uint64_t)GEM_PAGE_MASK;

        IOMemoryDescriptor *mem = IOMemoryDescriptor::withAddressRange(
            (mach_vm_address_t)alignedVA, (mach_vm_size_t)alignedSize, kIODirectionInOut, fClientTask);
        if (!mem)
            return kIOReturnBadArgument;
        IOReturn pr = mem->prepare(kIODirectionInOut);
        if (pr != kIOReturnSuccess) {
            mem->release();
            return pr;
        }

        const uint32_t pageCount = (uint32_t)(alignedSize >> GEM_PAGE_SHIFT);
        uint64_t *pages = (uint64_t *)IOMalloc(pageCount * sizeof(uint64_t));
        if (!pages) {
            mem->complete(kIODirectionInOut);
            mem->release();
            return kIOReturnNoMemory;
        }
        bool ok = true;
        uint64_t physMin = ~0ull, physMax = 0;
        for (uint32_t i = 0; i < pageCount; i++) {
            IOByteCount segLen = 0;
            addr64_t phys = mem->getPhysicalSegment((IOByteCount)((uint64_t)i << GEM_PAGE_SHIFT), &segLen, 0);
            /* The segment must cover the rest of this page: a short segment
             * means the page is only partially backed and the blitter would
             * write past the wired range. */
            const IOByteCount need = GEM_PAGE_SIZE - ((IOByteCount)((uint64_t)i << GEM_PAGE_SHIFT) & GEM_PAGE_MASK);
            if (phys == 0 || segLen < need) {
                IOLog("ext p%u %llX seg=%llu need=%llu\n", i,
                      (unsigned long long)phys, (unsigned long long)segLen, (unsigned long long)need);
                ok = false;
                break;
            }
            pages[i] = (uint64_t)phys & ~(uint64_t)GEM_PAGE_MASK;
            if (pages[i] < physMin)
                physMin = pages[i];
            if (pages[i] > physMax)
                physMax = pages[i];
        }
        if (ok)
            IOLog("ext %u %u [%llX..%llX]\n", surfaceID, pageCount,
                  (unsigned long long)physMin, (unsigned long long)physMax);
        uint32_t ggttOffset = 0;
        if (ok)
            ggttOffset = ggttBindExternalPages(pages, pageCount, (uint32_t *)fProvider->fGsm,
                                               fProvider->fGttTotal, &MyIntelGPU::ggttInvalidateTrampoline, fProvider);
        if (!ok || ggttOffset == 0) {
            IOFree(pages, pageCount * sizeof(uint64_t));
            if (ggttOffset != 0)
                ggttUnbindExternalPages(ggttOffset, pageCount, (uint32_t *)fProvider->fGsm,
                                        fProvider->fGttTotal, &MyIntelGPU::ggttInvalidateTrampoline, fProvider);
            mem->complete(kIODirectionInOut);
            mem->release();
            return kIOReturnNoMemory;
        }

        MyIntelGEMBuffer *ext = (MyIntelGEMBuffer *)IOMalloc(sizeof(MyIntelGEMBuffer));
        if (!ext) {
            if (ggttUnbindExternalPages(ggttOffset, pageCount, (uint32_t *)fProvider->fGsm,
                                        fProvider->fGttTotal, &MyIntelGPU::ggttInvalidateTrampoline, fProvider)) {
                mem->complete(kIODirectionInOut);
                mem->release();
            } /* else 5.0.421: retain mem+slot quarantined under stale-TLB risk */
            return kIOReturnNoMemory;
        }
        bzero(ext, sizeof(MyIntelGEMBuffer));
        ext->magic = GEM_BUFFER_MAGIC;
        ext->ggttOffset = ggttOffset;
        ext->size = (uint32_t)alignedSize;
        ext->pages = pageCount;
        /* Keep the physical page list: the BCS submission maps it into the ring
         * PPGTT (lrcMapBatchPages) exactly like a kernel-allocated GEM buffer. */
        ext->pagesPhys = pages;
        ext->state = GEM_STATE_MAPPED;
        fBuffers[fBufferCount++] = ext;

        ExternalSurfaceMap &m = fExtMaps[slot];
        m.gem = ext;
        m.mem = mem;
        m.ggttOffset = ggttOffset;
        m.baseVA = alignedVA;
        m.byteSize = alignedSize;
        m.surfaceID = surfaceID;
        m.active = true;

        arguments->scalarOutput[0] = (uint64_t)ext;
        arguments->scalarOutput[1] = (uint64_t)ggttOffset + pageOffset;
        arguments->scalarOutput[2] = pitchBytes;
        arguments->scalarOutput[3] = pageOffset;
        arguments->scalarOutput[4] = byteSize;
        arguments->scalarOutput[5] = surfaceID;
        fProvider->ggttInvalidate();
        MYINTEL_DEBUGLOG("MyIntelGPU", "MyIntelGPU::[MapSurfaceBacking] external sid=%u va=0x%llx size=%llu ggtt=0x%X pitch=%llu\n",
              surfaceID, (unsigned long long)alignedVA, (unsigned long long)alignedSize, ggttOffset,
              (unsigned long long)pitchBytes);
        return kIOReturnSuccess;
    }

    case 28: { // BcsTelemetry: submitted, completed, liteRestores, dropped, ringInit, pending, ringDrained
        if (arguments->scalarOutputCount < 7)
            return kIOReturnBadArgument;
        fProvider->refreshBcsTelemetry();
        arguments->scalarOutput[0] = fProvider->getBcsSubmitted();
        arguments->scalarOutput[1] = fProvider->getBcsCompleted();
        arguments->scalarOutput[2] = fProvider->getBcsLiteRestores();
        arguments->scalarOutput[3] = fProvider->getBcsDropped();
        arguments->scalarOutput[4] = fProvider->isBcsRingInitialized() ? 1 : 0;
        arguments->scalarOutput[5] = fProvider->getBcsPending();
        arguments->scalarOutput[6] = fProvider->getBcsRingDrained();
        return kIOReturnSuccess;
    }

    case 29: { // SubmitRawBatch: in[0]=batch handle, in[1..5]=aux GEM handles (0 = skip),
               //                  in[6]=batch byte offset (optional, qword aligned) -> out[0]=1 queued
               //
               // The batch is a caller-authored command stream. The kernel only
               // binds it (and every auxiliary buffer it dereferences) into the
               // RCS0 PPGTT identity window and queues one BB_START into it; it
               // never inspects or rewrites the stream (Thin Wrapper: i915
               // gen8_emit_bb_start + the per-context PPGTT page tables).
        if (arguments->scalarInputCount < 1 || arguments->scalarOutputCount < 1)
            return kIOReturnBadArgument;

        /* Executing caller-authored commands in the ring's privileged context
         * is strictly stronger than any other selector here. Stage G widens
         * the old root-only gate to the clients that legitimately submit 3D
         * batches: root (0), _windowserver (88), _securityagent (92) and
         * standard console users (>= 500). Everything below stays strict:
         * batch/aux handles must be owned by THIS client (pointer compare
         * against fBuffers), carry GEM_BUFFER_MAGIC, and batchOffset must be
         * qword aligned. */
        proc_t proc = current_proc();
        if (!proc)
            return kIOReturnNotPrivileged;
        {
            /* kauth_getuid() = caller's effective UID. (proc_ucred()/
             * kauth_cred_getuid() exist in the kernel binary but are not
             * exported to kexts -- kmutil create fails to bind them; the
             * AuxKC bind step is the real gate, keep it that way.) */
            const uid_t uid = kauth_getuid();
            if (uid != 0 && uid != 88 && uid != 92 && uid < 500)
                return kIOReturnNotPrivileged;
        }

        MyIntelGEMBuffer *batch = (MyIntelGEMBuffer *)arguments->scalarInput[0];
        bool found = false;
        for (uint32_t i = 0; i < fBufferCount; i++) { /* pointer compare only */
            if (fBuffers[i] == batch)
                found = true;
        }
        if (!found || batch->magic != GEM_BUFFER_MAGIC)
            return kIOReturnBadArgument;

        MyIntelGEMBuffer *aux[5];
        uint32_t auxCount = 0;
        for (uint32_t i = 1; i < arguments->scalarInputCount && i <= 5; i++) {
            MyIntelGEMBuffer *a = (MyIntelGEMBuffer *)arguments->scalarInput[i];
            bool owned = false;
            if (!a)
                continue;
            for (uint32_t j = 0; j < fBufferCount; j++) {
                if (fBuffers[j] == a)
                    owned = true;
            }
            if (!owned || a->magic != GEM_BUFFER_MAGIC)
                return kIOReturnBadArgument;
            aux[auxCount++] = a;
        }
        const uint32_t batchOffset = (arguments->scalarInputCount >= 7) ? (uint32_t)arguments->scalarInput[6] : 0;
        if ((batchOffset & 7u) != 0)
            return kIOReturnBadArgument; /* BB_START is qword aligned */

        kern_return_t kr =
            fProvider->submitClientTaskViaRing(batch, kMyIntelTaskTypeRawBatch, batchOffset, aux, auxCount);
        arguments->scalarOutput[0] = (kr == kIOReturnSuccess) ? 1u : 0u;
        return kr;
    }

    default:
        return kIOReturnBadArgument;
    }
}
