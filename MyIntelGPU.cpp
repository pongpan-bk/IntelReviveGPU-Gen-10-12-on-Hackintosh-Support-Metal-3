#ifndef DEC_BUFFER_VCS
#define DEC_BUFFER_VCS "MyIntelGPUVCS"
#endif
#ifndef DEC_BUFFER_IOUserClient
#define DEC_BUFFER_IOUserClient "IOUserClient"
#endif
#ifndef DEC_BUFFER_VCSClient
#define DEC_BUFFER_VCSClient "MyIntelGPUVCSClient"
#endif
#ifndef DEC_BUFFER_GPUClient
#define DEC_BUFFER_GPUClient "MyIntelGPUClient"
#endif

#include "MyIntelGPUVersion.h" /* MYINTELGPU_BUNDLE_VERSION — stamp supplies the version, never a hand-edited string */
#include "MyIntelGPU.hpp"
#include "MyIntelGPUClient.hpp"
#if !MYINTEL_THIN_BRIDGE
#include "IntelFramebuffer.hpp"
#include "MyIntelFramebuffer.hpp"
#endif
#include <mach/mach_time.h>
#include <mach/machine.h> /* ml_at_interrupt_context — IRQ-context guard for forcewake paths */
#if !MYINTEL_THIN_BRIDGE
#include "MyIntelAccelerator.hpp"
#endif
#include "MyIntelRing.hpp"
#include "MyIntelGEMBuffer.hpp" /* GEM_PAGE_SIZE for VRAM pool sizing */
#include "MyIntelVCSClient.h"

#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

/* ── Binary-embedded credits — compiled into .kext bytecode.
 * Without source code these strings cannot be removed or altered. */
static const char kMyIntelGPUCredits[] =
    "MyIntelGPU v" MYINTELGPU_BUNDLE_VERSION " | First Custom iGPU Driver for Intel Core 5 120U on macOS\n"
    "Author: pongpan-bk | https://github.com/pongpan-bk/IntelReviveGPU-Gen-10-12-on-Hackintosh-Support-Metal-3\n";

/* 2.0.224: early-boot progress marker (see MyIntelGPU.hpp).
 * Persists the last startup phase to NVRAM so a hard boot hang can be
 * diagnosed after force power-off: `nvram myintelgpu-progress`. Also
 * always IOLog()s so the verbose screen shows it immediately. Degrades
 * silently if IODTNVRAM is not yet published in early boot. */
void mygpuProgress(const char *tag) {
    IOLog("prog %s\n", tag);
    IORegistryEntry *nvram = IORegistryEntry::fromPath("IODTNVRAM", gIOServicePlane);
    if (nvram) {
        OSData *data = OSData::withBytes(tag, (uint32_t)strlen(tag));
        if (data) {
            nvram->setProperty("myintelgpu-progress", data);
            data->release();
        }
        nvram->release();
    }
}

/*
 * _kmod_info — kmutil load kext
 *
 * KMOD_DECL name C identifier (token paste ##)
 * bundle ID "com.myintelgpu.driver" compile error
 *
 * : define kmod_info_t struct KMOD_DECL macro
 *
 * Struct layout (macOS 15.2 SDK):
 *   1 = next             0
 *   2 = info_version     KMOD_INFO_VERSION (=1)
 *   3 = id               -1U (0xFFFFFFFF)
 *   4 = name             "com.myintelgpu.driver"
 *   5 = version          MYINTELGPU_BUNDLE_VERSION (build-stamped from Info.plist)
 *   6 = reference_count  -1
 *   7 = reference_list   0
 *   8 = address          0
 *   9 = size             0
 *   10 = hdr_size         0
 *   11 = start            myintelgpu_module_start
 *   12 = stop             myintelgpu_module_stop
 */
extern "C" {
static int myintelgpu_module_start(kmod_info_t *ki, void *data) { return 0; }
static int myintelgpu_module_stop(kmod_info_t *ki, void *data) { return 0; }
kmod_info_t kmod_info = {0,
                         1,
                         -1U, /* next, info_version, id */
                         "com.myintelgpu.driver",
                         MYINTELGPU_BUNDLE_VERSION, /* name, version — build-stamped from Info.plist */
                         -1,
                         0,
                         0,
                         0,
                         0, /* ref_count, ref_list, addr, size, hdr_size */
                         myintelgpu_module_start,
                         myintelgpu_module_stop};
}

#ifndef kIOPCIMemorySpace64Bit
#define kIOPCIMemorySpace64Bit 0x1000000000000000ULL
#endif

/*
 * ─────────────────────────────────────────────────────────────────
 *  Gen11/12 GT Distributed Interrupt Registers
 *
 *  VERIFIED against torvalds/linux master (2026-08-11):
 *   - intel_gmd_interrupt_regs.h:  GEN11_GFX_MSTR_IRQ = 0x190010,
 *     GEN11_MASTER_IRQ = BIT(31), GEN11_DISPLAY_IRQ = BIT(16)
 *   - intel_gt_regs.h:  GEN11_GT_INTR_DW(x) = 0x190018 + x*4,
 *     GEN11_RENDER_COPY_INTR_ENABLE = 0x190030,
 *     GEN11_INTR_IDENTITY_REG(x) = 0x190060 + x*4,
 *     GEN11_INTR_DATA_VALID = BIT(31), ENGINE_CLASS bits 18:16,
 *     ENGINE_INSTANCE bits 25:20, ENGINE_INTR low 16,
 *     GEN11_IIR_REG_SELECTOR(x) = 0x190070 + x*4,
 *     GEN11_RCS0_RSVD_INTR_MASK = 0x190090,
 *     GEN11_BCS_RSVD_INTR_MASK = 0x1900a0
 *   - i915_reg.h: GT_RENDER_USER_INTERRUPT = BIT(0),
 *     GT_CS_MASTER_ERROR_INTERRUPT = BIT(3),
 *     GT_CONTEXT_SWITCH_INTERRUPT = BIT(8),
 *     GT_WAIT_SEMAPHORE_INTERRUPT = BIT(11)
 *
 *  NOTE: These live in the global MMIO space (offset 0x190010+), NOT
 *  under any engine mmio_base, and translateAddress() passes them
 *  through untouched (no transTable window covers 0x190000-0x190FFF).
 * ─────────────────────────────────────────────────────────────────
 */
#define GEN11_GFX_MSTR_IRQ 0x190010
#define GEN11_MASTER_IRQ (1U << 31)
#define GEN11_DISPLAY_IRQ (1U << 16)
#define GEN11_GT_DW_IRQ(x) (1U << (x))
#define GEN11_GT_INTR_DW(x) (0x190018 + (x) * 4)
#define GEN11_RENDER_COPY_INTR_ENABLE 0x190030
#define GEN11_INTR_IDENTITY_REG(x) (0x190060 + (x) * 4)
#define GEN11_INTR_DATA_VALID (1U << 31)
#define GEN11_INTR_ENGINE_CLASS_MASK 0x00070000
#define GEN11_INTR_ENGINE_INSTANCE_MASK 0x03F00000
#define GEN11_INTR_ENGINE_INTR_MASK 0x0000FFFF
#define GEN11_IIR_REG_SELECTOR(x) (0x190070 + (x) * 4)
#define GEN11_RCS0_RSVD_INTR_MASK 0x190090

#define GT_RENDER_USER_INTERRUPT (1U << 0)
#define GT_CS_MASTER_ERROR_INTERRUPT (1U << 3)
#define GT_CONTEXT_SWITCH_INTERRUPT (1U << 8)
#define GT_WAIT_SEMAPHORE_INTERRUPT (1U << 11)

/* gen11_gt_irq_postinstall() — masked vs. shared irq mask split.
 *   irqs  = USER | CS_MASTER_ERR | CTX_SWITCH | WAIT_SEM
 *   dmask = irqs<<16 | irqs   (dw0 enable + dw1 enable)
 *   smask = irqs<<16          (shared: only the shared/interrupt-dw1 half) */
#define GEN11_GT_IRQS \
    (GT_RENDER_USER_INTERRUPT | GT_CS_MASTER_ERROR_INTERRUPT | GT_CONTEXT_SWITCH_INTERRUPT | \
     GT_WAIT_SEMAPHORE_INTERRUPT)
#define GEN11_GT_DMASK ((GEN11_GT_IRQS << 16) | GEN11_GT_IRQS)
#define GEN11_GT_SMASK (GEN11_GT_IRQS << 16)

/*
 * RPS conversion helpers (i915 intel_rps.c intel_gpu_freq /
 * intel_gt_ns_to_pm_interval). Gen12 GT clock is 19.2 MHz: a nanosecond
 * interval becomes ns*19.2e6/1e9 = ns*192/10000 clock ticks, and the PM
 * interval is 16 ticks, rounded up.
 */
static uint32_t myintelRpsMhzFromHw(uint32_t hw) {
    return (hw * 50u + 1u) / 3u;
}

static uint32_t myintelRpsHwFromMhz(uint32_t mhz) {
    return (mhz * 3u + 25u) / 50u;
}

static const uint32_t kRpsBoostHoldMs = 5000;

static uint32_t myintelRpsPmInterval(uint64_t ns) {
    uint64_t cycles = (ns * 192ULL + 9999ULL) / 10000ULL;
    return (uint32_t)((cycles + 15ULL) / 16ULL);
}

/*
 * Xcode 15.4 (macOS 14 Sonoma) SDK changes:
 *   - OSMemoryBarrier() removed from kernel headers
 *   - kIOMapWriteCombined renamed to kIOMapWriteCombineCache
 *   - kIOMapInhibitCache  renamed to kIOMapCacheInhibit
 *   - getDeviceMemoryWithRegister() now takes 1 arg (UInt8 reg)
 * → use getDeviceMemoryWithIndex()
 *   - createMappingInTask() now requires 4 args
 *
 * Define fallback constants/macros SDK
 */
#ifndef OSMemoryBarrier
#define OSMemoryBarrier() __sync_synchronize()
#endif

#ifndef kIOMapWriteCombined
#define kIOMapWriteCombined kIOMapWriteCombineCache
#endif

#ifndef kIOMapInhibitCache
/* Xcode 15.4 removed kIOMapInhibitCache — compute from the existing shift */
#define kIOMapInhibitCache (1UL << kIOMapCacheShift)
#endif

/*
 * Macro IOKit runtime
 * IOService OSDefineMetaClassAndStructors
 */
#define super IOService
OSDefineMetaClassAndStructors(MyIntelGPU, IOService)

/*
 * IODebug — debug output kernel log
 *
 * IOLog ; comment
 * _EXTRA_DEBUG verbose dev
 *
 * NOTE: os_log was reverted (see MyIntelRing.cpp) — os_log sections broke
 * prelink/auxKC → boot failure. IOLog-only + dmesg capture (msgbuf=1MB).
 * Keep log volume bounded: unconditional logging in interrupt paths filled
 * msgbuf and made `log show 'sender == "MyIntelGPU"'` effectively hang.
 */
#include "myintel_debuglog.h"

#define IODebug(fmt, ...) MYINTEL_DEBUGLOG("MyIntelGPU", fmt, ##__VA_ARGS__)

// #define EXTRA_DEBUG /* log translate address */

/* retry MMIO */
#define BAR_RETRY_COUNT 3

#pragma mark -
#pragma mark - init / free

    /*
     * ─────────────────────────────────────────────────────────────────
     *  bool MyIntelGPU::init(OSDictionary *dict)
     *
     * IOService instance:
     * - super::init()
     * - member variables
     * -
     *
     * Linux: i915_driver_create() → devm_drm_dev_alloc()
     * ( Linux struct + drm_device allocator)
     * macOS C++ constructor pattern
     * ─────────────────────────────────────────────────────────────────
     */
    bool MyIntelGPU::init(OSDictionary *dict) {
    /*
     * : init IOService
     * super =
     */
    if (!super::init(dict)) {
        return false;
    }

    /*
     * Read Development parameters from the IOKit personality (Info.plist)
     * so the engine uses the real 64-bit address mode instead of relying on
     * Info.plist defaults. Mirrors Development.AddressMode -> currentAddressMode.
     */
    if (dict) {
        OSDictionary *development = OSDynamicCast(OSDictionary, dict->getObject("Development"));
        if (development) {
            OSNumber *addrMode = OSDynamicCast(OSNumber, development->getObject("AddressMode"));
            if (addrMode) {
                this->currentAddressMode = addrMode->unsigned32BitValue();
            }
        }
    }
    if (!this->currentAddressMode) {
        this->currentAddressMode = 64;
    }

    /*
     * 0/NULL
     * pointer map
     */
    fPCIDevice = NULL;
    fMMIOMap = NULL;
    fRegs = NULL;
    fApertureMap = NULL;
    fApertureVA = NULL;
    fApertureSize = 0;
    fDeviceID = 0;
    fRevision = 0;
    fGraphicsVer = 0;
    fFakeGen = 0;
    fUseGmdId = false;
    fGttTotal = 0;
    fMappableEnd = 0;
    fGsm = NULL;
    fScratchBuf = NULL;
    fScratchPte = 0;
    fwGgttOffset = 0;
    fwSize = 0;
    fHuCLoaded = false;
    fHuCDmad = false;
    fWOPCMReady = false;
    fCtbBlob = NULL;
    fGucAdsBlob = NULL;
    gucGgttOffset = 0;
    gucSize = 0;
    fGuCLoaded = false;
    fStolenBase = 0;
    fStolenSize = 0;
    fTransCount = 0;
    fMMIODesc = NULL;
    fApertureDesc = NULL;
#if !MYINTEL_THIN_BRIDGE
    fFramebuffer = NULL;
    fDisplayFramebuffer = NULL;
    fAccelerator = NULL;
#endif
    fPlaneNV12 = false;

    /* Interrupt plumbing — explicit zero so free()/stop() are safe even if
     * start() aborts before armEngineInterrupts(). */
    fInterruptEventSource = NULL;
    fWorkLoop = NULL;
    fInterruptsArmed = false;
    fStopping = false;
    fKickPending = false;
    fFirstIrqSeen = false;
    fInIrqContext = false;
    fFirstIrqMarked = false;
    fPendingMaster = 0;
    fCsbReadPtr = 0;
    fLastHwspSeqno = 0;
    fIrqFilterActive = false;
    fIrqTotal = 0;
    fIrqGt0 = 0;
    fIrqGt1 = 0;
    fIrqDisplay = 0;
    fStormTick = 0;
    fStormCount = 0;
    fMediaUserIrqCount = 0;
    fEdidLegacyDone = false;
    fEdidTimer = NULL;
    fEdidNotifier = NULL;

    /* Phase 5 — HW Acceleration */
    fRingRCS = NULL;
    fRingBCS = NULL;
    fRingCallbacks = NULL;
    fGemRingRCS = NULL;
    fGemRingBCS = NULL;
    fRingVCS = NULL;
    fGemRingVCS = NULL;
    fRingVCS2 = NULL;
    fGemRingVCS2 = NULL;
    fRingVECS = NULL;
    fGemRingVECS = NULL;
    fAccelBatchBuf = NULL;
    fAccelBatchSrcBuf = NULL;
    for (uint32_t i = 0; i < kMyIntelBcsPoolSize; i++)
        fBcsBatchPool[i] = NULL;
    fBcsBatchPoolCount = 0;
    fBcsFenceBuf = NULL;
    fRcsFenceBuf = NULL;
    fMilestoneBSurface = NULL;
    fMilestoneBCopy = NULL;
    fMilestoneBBatch = NULL;
    fMilestoneBLastSeqno = 0;
    fMilestoneBBusy = 0;
    fBcsSeqno = 0;
    fBcsFenceCompleted = 0;
    fBcsPubSubmitted = 0;
    fBcsPubCompleted = 0;
    fBcsPubValid = false;
    fPerfLastDev = 0;
    fPerfLastRen = 0;
    fPerfLastBlit = 0;
    fPerfLastTime = 0;
    fPerfInit = false;
    fPerfUtilDev = 0;
    fPerfUtilRen = 0;
    fPerfUtilBlit = 0;
    fPerfBusyUntilNs = 0;
    fBcsStateDumped = false;
    fBcsNeedsReset = false;
    fBcsNudgeHead = 0;
    fBcsNudgeStrikes = 0;
    for (uint32_t i = 0; i < kMyIntelBcsPoolSize; i++) {
        fBcsSlotSeqno[i] = 0;
        fBcsSlotPostfix[i] = 0;
    }
    fAccelInitialized = false;
    fEngineLock = NULL;
    fGucMmioLock = NULL;
    fVcsSubmitLock = NULL;
    fEngineLockCanaryBefore = 0;
    _engineLockPad0 = 0;
    fEngineLockCanaryAfter = 0;
    _engineLockPad1 = 0;

    /* Phase 6 — Power Management */
    fForceWakeRegs = NULL;
    fFWRefCount = 0;
    fFWLock = NULL;
    fFWPinned = false;
    fRC6Enabled = false;
    fRpsEnabled = false;
    fRpsRp0Mhz = 0;
    fRpsRp1Mhz = 0;
    fRpsRpnMhz = 0;
    fRpsReqMhz = 0;
    fRpsIdleTimer = NULL;
    fRpsLock = NULL;
    fMediaFWHeld = false;
    fMediaFWMissCount = 0;

    /*
     * clear translation table
     * entry 4 fields + name pointer = init
     */
    memset(fTransTable, 0, sizeof(fTransTable));

    IODebug("init() — OK");

    IOLog("%s", kMyIntelGPUCredits);
    return true;
}

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::free()
 *
 * object :
 * - resources
 * - IOKit stop() free()
 * - init() start()
 * resources (defensive coding)
 * ─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::free() {
    IODebug("free()");

    /*
     * MMIO mapping →
     * ( stop() )
     */
    if (fMMIOMap) {
        fMMIOMap->release();
        fMMIOMap = NULL;
    }
    if (fMMIODesc) {
        fMMIODesc->release();
        fMMIODesc = NULL;
    }
    if (fApertureMap) {
        fApertureMap->release();
        fApertureMap = NULL;
    }
    if (fApertureDesc) {
        fApertureDesc->release();
        fApertureDesc = NULL;
    }
    if (fGSMMap) {
        fGSMMap->release();
        fGSMMap = NULL;
    }
    if (fGSMDesc) {
        fGSMDesc->release();
        fGSMDesc = NULL;
    }
    fGsm = NULL;

#if !MYINTEL_THIN_BRIDGE
    if (fFramebuffer) {
        fFramebuffer->release();
        fFramebuffer = NULL;
    }

    if (fDisplayFramebuffer) {
        fDisplayFramebuffer->release();
        fDisplayFramebuffer = NULL;
    }

    /* Defensive — covers start() abort (stop() never ran) */
    if (fAccelerator) {
        fAccelerator->release();
        fAccelerator = NULL;
    }
#endif

    /* v3.3.4: fEngineLock is deliberately NEVER freed — see stop().
     * Nothing to release here. */

    /* Defensive — covers start() abort: event sources / workloop may have
     * been created but stop() never ran to release them. */
    if (fInterruptEventSource) {
        fInterruptEventSource->release();
        fInterruptEventSource = NULL;
    }
    if (fEdidNotifier) {
        fEdidNotifier->remove();
        fEdidNotifier->release();
        fEdidNotifier = NULL;
    }
    if (fDelayedDumpTimer) {
        fDelayedDumpTimer->release();
        fDelayedDumpTimer = NULL;
    }
    if (fVblankTimer) {
        fVblankTimer->release();
        fVblankTimer = NULL;
    }
    if (fWorkLoop) {
        fWorkLoop->release();
        fWorkLoop = NULL;
    }

    super::free();
}

#pragma mark -
#pragma mark - detectHardwareGeneration

/*
 * ─────────────────────────────────────────────────────────────────
 *  uint32_t MyIntelGPU::detectHardwareGeneration()
 *
 * + fFakeGen
 *
 * PCI Device ID → map :
 *    ADL-S (0x468x)  → Gen12 native
 *    ADL-P (0x469x)  → Gen12 native
 *    RPL-P (0xA7Ax)  → Gen12 native (same IP as ADL)
 *    ICL  (0x8A5x, 0x8A51, 0x8A5D, 0x8A70/0x8A71) → Gen11 (real), FakeGen=11 (native, no translation)
 *    TGL  (0x9A60)   → Gen12 native
 *    Unknown          → FakeGen=0 (pass-through)
 *
 *  Reference:
 *    include/drm/intel/pciids.h — INTEL_ADLS_IDS, INTEL_ADLP_IDS
 *    i915_pci.c pciidlist[]
 *
 * GMD_ID register (0xD8C) :
 * - Meteor Lake+ has_gmd_id=1
 * - register IP version
 * - fGraphicsVer >= 12.70 → MTL, path
 * ─────────────────────────────────────────────────────────────────
 */
uint32_t MyIntelGPU::detectHardwareGeneration(void) {
    uint32_t gen = 0;

    /*
     * fPCIDevice valid
     * → config space →
     */
    if (!fPCIDevice) {
        IODebug("ERROR: fPCIDevice is NULL");
        return 0;
    }

    /*
     * 1: PCI Device ID Revision ID
     *
     * PCI config space offset 0x00 = Vendor+Device (2+2 bytes)
     * kIOPCIConfigDeviceID = 0x02
     * kIOPCIConfigRevisionID = 0x08
     */
    fDeviceID = fPCIDevice->configRead16(kIOPCIConfigDeviceID);
    fRevision = fPCIDevice->configRead8(kIOPCIConfigRevisionID);

    IODebug("PCI DeviceID = 0x%04X, Revision = 0x%02X", fDeviceID, fRevision);

    /*
     * 2: Device ID
     *
     * top-level PCI ID ranges — (GT1/GT2/GT3)
     * map revision ID
     */
    switch (fDeviceID >> 8) {
    case 0x46: /* Alder Lake-S/P (0x468x-0x46Dx) */
        /*
         * Alder Lake uses native Gen12 register addressing.
         */
        gen = 12;
        fFakeGen = 12;
        IODebug("Detected Alder Lake (Gen12) — native MMIO addressing");
        break;

    case 0x8A: /* Ice Lake (0x8A50-0x8A5D, 0x8A70, 0x8A71) */
        /* Ice Lake is Gen11; no generation translation is needed. */
        gen = 11;
        fFakeGen = 11;
        IODebug("Detected Ice Lake (Gen11) — native mode");
        break;

    case 0x9A: /* Tiger Lake (0x9A60-0x9A70) */
        /* Tiger Lake uses native Gen12 register addressing. */
        gen = 12;
        fFakeGen = 12;
        IODebug("Detected Tiger Lake (Gen12) — native MMIO addressing");
        break;

    case 0xA7: /* Raptor Lake-U (0xA7AC) — Alder Lake-P silicon, i915: alderlake_p (display 13.00) */
        /*
         * RPL-U = ADL-P refresh: same Gen12.2 media IP as Alder Lake.
         */
        gen = 12;
        fFakeGen = 12;
        IODebug("Detected Raptor Lake (Gen12) — native MMIO addressing");
        break;

    default:
        /*
         * — pass-through
         * translateAddress() offset
         */
        gen = 0;
        fFakeGen = 0;
#ifdef EXTRA_DEBUG
        IODebug("Unknown device 0x%04X — pass-through mode", fDeviceID);
#endif
        break;
    }

    /*
     * 3: GMD_ID register ( Gen12+)
     *
     * GMD_ID_GRAPHICS (0xD8C):
     *   bit [31:22] = Architecture version (0x00C = 12 for TGL/ADL)
     *   bit [21:14] = Release (0x05 = 5 for ADL)
     *   bit [5:0]   = Stepping (revision)
     *
     * exception: register
     * fFakeGen
     *
     * Reference: intel_device_info.c intel_ipver_early_init()
     */
    if (fRegs && gen >= 12) {
        uint32_t gmdId = 0;

        /*
         * register 0xD8C
         * readReg32() dereference translation
         * ( 0xD8C translation)
         */
        gmdId = readReg32(GMD_ID_GRAPHICS);

        if (gmdId != 0 && gmdId != 0xFFFFFFFF) {
            /*
             * GMD_ID —
             * graphics IP version
             *
             * GMD_ID_ARCH_MASK   = bits 31:22 (>> 22)
             * GMD_ID_RELEASE_MASK = bits 21:14 (>> 14) & 0xFF
             */
            uint32_t arch = (gmdId >> 22) & 0x3FF; /* Architecture */
            uint32_t rel = (gmdId >> 14) & 0xFF;   /* Release */

            IODebug("GMD_ID = 0x%08X (arch=%u, rel=%u)", gmdId, arch, rel);

            /*
             * GMD_ID architecture = 0x00C (12)
             * → version
             */
            if (arch >= 12) {
                fGraphicsVer = (arch << 4) | rel; /* 12.5 → 0xC5 */
                fUseGmdId = true;
                IODebug("GMD_ID confirmed: graphics version %u.%u", arch, rel);
            }
        } else {
            /*
             * GMD_ID all-0 all-1 — register
             * device ID fallback
             */
            IODebug("GMD_ID not available — using PCI ID fallback");
        }
    }

    /* Gen11 (ICL) and Gen12 families (ADL/TGL/RPL) are NATIVE — force fFakeGen=gen, no FakeID translation */
    if (gen >= 11) {
        fFakeGen = (uint8_t)gen;
        if (fGraphicsVer == 0 || fGraphicsVer < gen) {
            fGraphicsVer = gen;
        }
        IODebug("Native Gen%u enforced: fFakeGen=%u fGraphicsVer=%u", gen, fFakeGen, fGraphicsVer);
    }

    /*
     * fGraphicsVer set GMD_ID
     */
    if (fGraphicsVer == 0) {
        fGraphicsVer = gen; /* fallback */
    }

    return gen;
}

#pragma mark -
#pragma mark - buildTranslationTable

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::buildTranslationTable()
 *
 * Register Offset
 *
 * :
 * - macOS Intel driver (AppleIntelICLGraphics) compile
 * register layout Ice Lake (Gen11)
 * - macOS Ring Tail Register VCS0
 * address = 0x1C0000 + 0x80 = 0x1C0080
 * - Alder Lake VCS0 register
 *      address = 0x1C0000 + 0x80 = 0x1C0080
 * - ICL and Gen12 share bases for media/cursor; only PCH differs
 *
 * : translateAddress() offset 0x1C0080
 * 0x1C0080
 *
 * Engine :
 *    VCS0:   fake 0x1C0000 → real 0x1C0000  (Video Decode — same offset on ICL)
 *    VECS0:  fake 0x1C8000 → real 0x1C8000  (Video Encode — same offset on ICL)
 *    RCS0:   fake 0x02000 → real 0x02000  (Render — RENDER_RING_BASE=0x2000 on all gens)
 *    BCS0:   fake 0x22000 → real 0x22000   (Blitter = same)
 *
 *  Cursor:
 *    Pipe B: fake 0x71080 → real 0x71080 (same on ICL)
 *    Pipe A/C: same
 *
 *  PCH (South Display):
 *    ICL (CNP PCH): 0x48000-0x48FFF → RPL (TGP PCH): 0xC8000-0xC8FFF (delta 0x80000)
 *
 *  Reference:
 *    intel_engine_cs.c engine mmio_bases[]
 *    intel_display_regs.h CURSOR_*_BASE macros
 * ─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::buildTranslationTable(void) {
    /* Native Gen11/Gen12+ (ICL/ADL/TGL/RPL) — fully native, no FakeID translation table. */
    if (fFakeGen >= 12) {
        IODebug("Native Gen12+ (Gen%u/FakeGen%u) — skipping translation table", fGraphicsVer, fFakeGen);
        fTransCount = 0;
        memset(fTransTable, 0, sizeof(fTransTable));
        return;
    }
    /*
     *
     */
    fTransCount = 0;
    memset(fTransTable, 0, sizeof(fTransTable));

    if (fFakeGen == fGraphicsVer || fFakeGen == 0) {
        IODebug("Native Gen%u — no fake-Gen11 translation table", fFakeGen);
        return;
    }

    IODebug("Building translation table (FakeGen=%u, RealGen=%u)", fFakeGen, fGraphicsVer);

    /*
     * Entry 0: RCS0 (Render) —
     *
     * entry debug
     * RCS0 offset (0x02000)
     */
    fTransTable[fTransCount].name = "RCS0";
    fTransTable[fTransCount].fakeBase = RCS0_BASE_FAKE;
    fTransTable[fTransCount].realBase = RCS0_BASE_REAL;
    fTransTable[fTransCount].windowSize = ENGINE_WINDOW_SIZE;
    {
        fTransTable[fTransCount].enabled = true;
    }
    fTransCount++;

    /*
     * Entry 1: VCS0 (Video Decode) —
     *
     * Ice Lake:     0x1C0000
     * Raptor Lake:  0x1C0000
     *
     * offset delta = 0x000000 (same register layout)
     *
     * register :
     *   0x1C0000 + 0x80 = ENGINE_TAIL (Ring Tail Pointer)
     *   0x1C0000 + 0x34 = ENGINE_HEAD (Ring Head Pointer)
     *   0x1C0000 + 0x3C = ENGINE_CTL  (Ring Control)
     *   0x1C0000 + 0x38 = ENGINE_START (Ring Start Address)
     *   0x1C0000 + 0x30 = HWSTAM (Hardware Status Mask)
     *
     * reference: intel_engine_regs.h — RING_TAIL, RING_HEAD
     */
    fTransTable[fTransCount].name = "VCS0 (Video Decode)";
    fTransTable[fTransCount].fakeBase = VCS0_BASE_FAKE; /* 0x1C0000 */
    fTransTable[fTransCount].realBase = VCS0_BASE_REAL; /* 0x1C0000 */
    fTransTable[fTransCount].windowSize = ENGINE_WINDOW_SIZE;
    fTransTable[fTransCount].enabled = true;
    fTransCount++;

    /*
     * Entry 2: BCS0 (Blitter) —
     *
     * offset (0x22000)
     * blit buffer / memory copy
     */
    fTransTable[fTransCount].name = "BCS0 (Blitter)";
    fTransTable[fTransCount].fakeBase = BCS0_BASE_FAKE; /* 0x22000 */
    fTransTable[fTransCount].realBase = BCS0_BASE_REAL; /* 0x22000 */
    fTransTable[fTransCount].windowSize = ENGINE_WINDOW_SIZE;
    fTransTable[fTransCount].enabled = false; /* */
    fTransCount++;

    /*
     * Entry 3: VECS0 (Video Encode) —
     *
     * Ice Lake:     0x1C8000
     * Raptor Lake:  0x1C8000
     *
     * offset delta = 0x000000 (same register layout)
     *
     * register: RING_TAIL, RING_HEAD, RING_CTL, RING_START, HWSTAM
     */
    fTransTable[fTransCount].name = "VECS0 (Video Encode)";
    fTransTable[fTransCount].fakeBase = VECS0_BASE_FAKE; /* 0x1C8000 */
    fTransTable[fTransCount].realBase = VECS0_BASE_REAL; /* 0x1C8000 */
    fTransTable[fTransCount].windowSize = ENGINE_WINDOW_SIZE;
    fTransTable[fTransCount].enabled = true;
    fTransCount++;

    /*
     * Entry 4: Cursor Pipe B —
     *
     * Ice Lake:    CUR_BASE Pipe B = 0x71080 (IVB-style)
     * Raptor Lake: CUR_BASE Pipe B = 0x71080
     *
     * register 0x71080:
     *   +0x00 = CURCNTR  (cursor control)
     *   +0x04 = CURBASE  (cursor surface base address)
     *   +0x08 = CURPOS   (cursor position)
     *   +0x0C = CURBSIZE (cursor buffer size)
     *
     * Pipe B cursor offset is the same on ICL and Gen12.
     *
     * Reference: intel_display_regs.h — CURSOR_A/B/C_OFFSET
     *            _CURABASE = 0x70080, _CURBBASE = 0x71080 (IVB+ / ICL+)
     */
    fTransTable[fTransCount].name = "Cursor Pipe B";
    fTransTable[fTransCount].fakeBase = CURSOR_B_FAKE; /* 0x71080 */
    fTransTable[fTransCount].realBase = CURSOR_B_REAL; /* 0x71080 */
    fTransTable[fTransCount].windowSize = 0x40;        /* 64 bytes */
    fTransTable[fTransCount].enabled = true;
    fTransCount++;

    /*
     * Entry 5: PCH (South Display) —
     *
     * Ice Lake:      PCH display registers at 0x48000-0x48FFF (CNP PCH)
     * Raptor Lake:   PCH display registers at 0xC8000-0xC8FFF (TGP PCH)
     *
     * :
     * - Panel Power Sequencing (PP_CONTROL etc. PCH)
     *   - Backlight PWM (BLC_PWM_CTL = 0x48250 → 0xC8250)
     *   - PCH GPIO, PCH misc
     *
     * The only real translation delta in the ICL→Gen12 table.
     *
     * Reference: intel_display_regs.h
     */
    fTransTable[fTransCount].name = "PCH Display";
    fTransTable[fTransCount].fakeBase = PCH_DISPLAY_BASE_FAKE; /* 0x48000 */
    fTransTable[fTransCount].realBase = PCH_DISPLAY_BASE_REAL; /* 0xC8000 */
    fTransTable[fTransCount].windowSize = PCH_DISPLAY_WINDOW;  /* 0x1000 */
    fTransTable[fTransCount].enabled = true;
    fTransCount++;

    /*
     * Entry 6: Cursor Pipe D — RPL (no pipe D on ICL)
     *
     * RPL pipe D cursor offset = 0x73080.
     * ICL has no pipe D — this entry is disabled under Fake Gen11.
     *
     * disabled = true + real==fake → pass-through ( mode native)
     * fGraphicsVer >= 12 fFakeGen == 11 → pipe D
     */
    fTransTable[fTransCount].name = "Cursor Pipe D";
    fTransTable[fTransCount].fakeBase = CURSOR_D_FAKE; /* 0x73080 */
    fTransTable[fTransCount].realBase = CURSOR_D_REAL; /* 0x73080 */
    fTransTable[fTransCount].windowSize = 0x40;
    fTransTable[fTransCount].enabled = false; /* — pipe D (no pipe D on ICL) */
    fTransCount++;

    /*
     * Done — debug
     */
    IODebug("Translation table built with %d entries:", fTransCount);
    for (int i = 0; i < fTransCount; i++) {
        IODebug("  [%d] %s: 0x%04X → 0x%04X %s", i, fTransTable[i].name, fTransTable[i].fakeBase,
                fTransTable[i].realBase, fTransTable[i].enabled ? "[active]" : "[skipped]");
    }
}

#pragma mark -
#pragma mark - translateAddress (CORE FAKEID LOGIC)

/*
 * ─────────────────────────────────────────────────────────────────
 *  uint32_t MyIntelGPU::translateAddress(uint32_t fakeOffset)
 *
 * FakeID — MMIO register offset
 *
 * offset macOS (Ice Lake expected address)
 * offset Alder Lake
 *
 *  Algorithm:
 *    for each entry in fTransTable:
 *        if offset >= entry.fakeBase
 *        && offset <  entry.fakeBase + entry.windowSize:
 * if !entry.enabled → return offset ()
 *            realOffset = entry.realBase + (offset - entry.fakeBase)
 *            return realOffset
 * return offset ( entry → pass-through)
 *
 *  Edge Cases:
 * - Register common (0x60000 transcoder,
 *      0x70000 pipe, 0x44400 interrupts) → pass-through
 * - offset windowSize → return offset ("partial match"
 * )
 * - fFakeGen == 0 → return offset (unknown device)
 *
 *  Performance Note:
 * readReg32/writeReg32 ( framebuffer/
 * acceleration). loop 8 entries 1 read → ~8 cmp + branch.
 * x86_64 cost ≈ 2-3 ns →
 *
 * optimize: entry
 * (cursor, VCS0, VECS0, ...) entry = return
 * ─────────────────────────────────────────────────────────────────
 */
uint32_t MyIntelGPU::translateAddress(uint32_t fakeOffset) {
    /* Native Gen11+ (ICL/ADL/TGL/RPL) — direct pass-through. */
    if (fFakeGen >= 12) {
        return fakeOffset;
    }

    /* 🚨 แก้ทาง: บังคับยอมให้คำสั่งช่วงแอดเดรส Global MMIO (0x190000 - 0x19FFFF)
     * ของชิปยุคใหม่ ทะลุผ่านตัวแปลไปหาฮาร์ดแวร์ตรงๆ โดยไม่โดนสูตรแปลงค่า Ice Lake เก่าเตะทิ้ง
     *  covers: GT interrupt regs, BT killer, flash cache */
    if (fakeOffset >= 0x190000 && fakeOffset <= 0x19FFFF) {
        return fakeOffset;
    }

    /*
     * FakeGen == 0 () →
     * Fake →
     */
    if (fFakeGen == 0 || fFakeGen == fGraphicsVer) {
        return fakeOffset;
    }

    /*
     * translation
     *
     * offset macOS fakeBase ~ fakeBase+size
     * → realBase + offset
     *
     * : fakeOffset = 0x48250
     *       entry.fakeBase = 0x48000, entry.realBase = 0xC8000
     *       offset_in_window = 0x48250 - 0x48000 = 0x250
     *       realOffset = 0xC8000 + 0x250 = 0xC8250
     *       return 0xC8250 ✓
     */
    for (int i = 0; i < fTransCount; i++) {
        RegisterTranslationEntry *entry = &fTransTable[i];

        if (!entry->enabled) {
            continue;
        }

        /*
         * offset entry
         * range check mask
         * ( window power of two)
         */
        if (fakeOffset >= entry->fakeBase && fakeOffset < entry->fakeBase + entry->windowSize) {

            /*
             * offset
             * offset_in_window = fakeOffset - entry->fakeBase
             * realOffset = entry->realBase + offset_in_window
             */
            uint32_t offset_in_window = fakeOffset - entry->fakeBase;
            uint32_t realOffset = entry->realBase + offset_in_window;

#ifdef EXTRA_DEBUG
            IODebug("translate: 0x%04X → 0x%04X (%s, +0x%X in window)", fakeOffset, realOffset, entry->name,
                    offset_in_window);
#endif

            return realOffset;
        }
    }

    /*
     * translation entry
     * offset register "" (common register)
     * 0x70000 (pipe register), 0x60000 (transcoder), 0x44400 (interrupt)
     * →
     */
    return fakeOffset;
}

#pragma mark -
#pragma mark - MMIO Read / Write

/*
 * ─────────────────────────────────────────────────────────────────
 *  uint32_t MyIntelGPU::readReg32(uint32_t offset)
 *
 * 32-bit register MMIO BAR0
 *
 *  Flow:
 *    1. translateAddress(offset) → realOffset (FakeID)
 * 2. fRegs != NULL (mapping )
 * 3. OSMemoryBarrier() — compiler barrier
 * 4. volatile pointer compiler optimize
 *       (volatile ∀ registers)
 *    5. OSSynchronizeIO() — memory barrier guarantee
 * /
 *    6. return value
 *
 *  Memory Barrier Explanation:
 * OSMemoryBarrier(): compiler reorder ()
 *    OSSynchronizeIO():   CPU memory fence (mfence/lfence)
 * DMA
 *
 *  ⚠️ Performance: OSSynchronizeIO() after a read is redundant on x86_64
 *  because the x86/x64 memory model guarantees that reads are not
 *  reordered with other reads (TSO — Total Store Order). A compiler
 *  barrier + volatile access is sufficient.
 *
 *  On ARM64 (Apple Silicon), reads *can* be reordered so a DMB is
 *  needed.  We use a read-specific barrier on ARM64 to avoid the
 *  expensive full mfence on x86_64.
 *
 *  Reference: Linux intel_uncore_read -> __raw_i915_read32 + mb()
 *             Apple IOKit: OSSynchronizeIO() ≈ dmb() on ARM64
 *                                          ≈ mfence on x86_64
 * ─────────────────────────────────────────────────────────────────
 */
uint32_t MyIntelGPU::readReg32(uint32_t offset) {
    uint32_t realOffset;
    uint32_t value;

    /*
     * offset Fake
     */
    realOffset = translateAddress(offset);

    /*
     * fRegs map address kernel space
     * → return 0xFF (all-ones = "no device")
     *
     * VMware virtual GPU: BAR0 map VA ( 0x2000) → address valid
     * guard isValidRegs() NULL check
     */
    if (!isValidRegs()) {
        IODebug("WARNING: readReg32(0x%04X) — invalid regs VA (fRegs=%p, va=0x%llX)", realOffset, fRegs,
                reinterpret_cast<uint64_t>(fRegs));
        return 0xFFFFFFFF;
    }

    /*
     * Compiler barrier: compiler
     * / memory register read
     */
    OSMemoryBarrier();

    /*
     * register volatile pointer:
     * - volatile → compiler ( cache)
     * - IOMemoryMap::getVirtualAddress() → virtual address BAR0
     * - fRegs uint8_t* +
     * realOffset byte offset
     */
    value = *((volatile uint32_t *)(fRegs + realOffset));

    /*
     * Hardware memory barrier:
     *
     * On x86_64: reads are strongly ordered (TSO model).  The volatile
     * access + compiler barrier (OSMemoryBarrier above) guarantees
     * the read happens in program order.  No full mfence needed.
     *
     * On ARM64: reads CAN be reordered — insert a DMB read barrier
     * to prevent the CPU from reordering this read with subsequent reads.
     *
     * writeReg32() still uses OSSynchronizeIO() to drain the store
     * buffer — that's where the full barrier is truly required.
     */
#if defined(__aarch64__)
    __asm__ volatile("dmb ishld" ::: "memory");
#endif

    return value;
}

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::writeReg32(uint32_t offset, uint32_t value)
 *
 * 32-bit register MMIO BAR0
 *
 *  Flow:
 *    1. translateAddress(offset)
 * 2. fRegs
 *    3. volatile write
 * 4. OSSynchronizeIO() — !
 * write Engine Ring Register:
 * - RING_TAIL → fence → hardware value
 * - GFX_FLSH_CNTL → TLB flush → complete
 * - Interrupt masking → immediate effect
 * 5. (optional) extra IODelayWriteCombined() WC area
 *
 * NB: register write compiler barrier
 * write flush
 * OSSynchronizeIO()
 *
 *  Reference: Linux intel_uncore_write -> __raw_i915_write32 + mb()
 * ─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::writeReg32(uint32_t offset, uint32_t value) {
    uint32_t realOffset;

    /*
     * offset Fake
     */
    realOffset = translateAddress(offset);

    /*
     * Guard: fRegs kernel space
     * (VMware virtual GPU map BAR0 VA ~0x2000 → invalid)
     */
    if (!isValidRegs()) {
        IODebug("WARNING: writeReg32(0x%04X, 0x%08X) — invalid regs VA (fRegs=%p)", realOffset, value, fRegs);
        return;
    }

    /*
     * register
     * volatile — CPU buffer
     */
    *((volatile uint32_t *)(fRegs + realOffset)) = value;

    /*
     * Memory Barrier — !
     *
     * write register
     * write transaction PCI bus return
     *
     * : CPU merge write
     * execute out-of-order → register
     * Ring Tail Register
     * ( flush → GPU tail → scheduler )
     *
     * OSSynchronizeIO() = full memory barrier (sfence/mfence)
     */
    OSSynchronizeIO();
}

#pragma mark -
#pragma mark - Aperture (BAR2) Access

/*
 * ─────────────────────────────────────────────────────────────────
 *  uint32_t readAperture32 / writeAperture32
 *
 * Aperture (BAR2 / GMADR) CPU-mappable window GGTT
 * - Ice Lake:    aperture 256MB ( 512MB)
 * - Alder Lake: aperture 256MB-1GB ( config)
 *
 * access WC (Write-Combined) mapping
 * CPU→GPU transfer
 *
 *  Linux counterpart:
 *    io_mapping_map_wc(&ggtt->iomap, offset) → ioremap_wc(bar2)
 *    ggtt->iomap.data = ioremap_wc(ggtt->gmadr.start, aperture_size)
 *
 *  macOS IOKit:
 *    mapDeviceMemoryWithIndex(2) → map BAR2
 * kIOMapWriteCombined WC semantics
 * ( default = cache-disabled (UC) safe )
 * ─────────────────────────────────────────────────────────────────
 */
uint32_t MyIntelGPU::readAperture32(uint64_t apertureOffset) {
    if (!fApertureVA) {
        IODebug("WARNING: readAperture32(0x%llX) — fApertureVA is NULL", apertureOffset);
        return 0xFFFFFFFF;
    }

    if (apertureOffset >= fApertureSize) {
        IODebug("WARNING: readAperture32(0x%llX) — out of bounds (size=0x%llX)", apertureOffset, fApertureSize);
        return 0xFFFFFFFF;
    }

    OSMemoryBarrier();
    uint32_t value = *((volatile uint32_t *)(fApertureVA + apertureOffset));
    OSSynchronizeIO();
    return value;
}

void MyIntelGPU::writeAperture32(uint64_t apertureOffset, uint32_t value) {
    if (!fApertureVA) {
        IODebug("WARNING: writeAperture32(0x%llX) — fApertureVA is NULL", apertureOffset);
        return;
    }

    if (apertureOffset >= fApertureSize) {
        IODebug("WARNING: writeAperture32(0x%llX) — out of bounds", apertureOffset);
        return;
    }

    *((volatile uint32_t *)(fApertureVA + apertureOffset)) = value;

    /*
     * Write-Combined buffer flush
     *
     * aperture map WC:
     * CPU buffered writes flush
     * → IODelayWriteCombined() flush WC buffer
     * → OSSynchronizeIO()
     *
     * map UC (uncacheable):
     * write bus → flush
     * (≈ 1/10 bandwidth WC)
     *
     * OSSynchronizeIO() simple and safe
     */
    OSSynchronizeIO();

    /*
     * IODelayWriteCombined(address) — flush WC buffer
     * ( x86_64, IODelayWriteCombined WC region
     * flush pending writes)
     * *((volatile uint32_t *)(fApertureVA)) = value;
     * address destination
     * safest = OSSynchronizeIO()
     */
}

#pragma mark -
#pragma mark - GGTT Management

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::ggttInvalidate(void)
 *
 * TLB Invalidate GPU
 *
 * GGTT TLBs (Translation Lookaside Buffers) cache
 * page table entries PTE GSM
 * invalidate hardware PTE
 *
 * Linux i915 ggtt->invalidate() (gt/intel_ggtt.c:197-198, VERIFIED):
 *   intel_uncore_write_fw(uncore, GFX_FLSH_CNTL_GEN6, GFX_FLSH_CNTL_EN);
 *   intel_uncore_read_fw(uncore, GFX_FLSH_CNTL_GEN6);
 *
 *  Register: GFX_FLSH_CNTL_GEN6 = 0x101008 (i915 gt/intel_gt_regs.h:1475)
 *    write GFX_FLSH_CNTL_EN (1<<0) → invalidate
 *    ⚠️ writing 0 = no-op (EN bit must be set) — the old kext wrote 0
 *
 * → dummy read (posting read) → invalidate complete
 * ─────────────────────────────────────────────────────────────────
 */
/*
 * 5.0.421 two-phase GGTT invalidate. Correct MMU order on release is:
 *   acquire forcewake (BEGIN, fail-closed gate) → clear PTEs + barrier →
 *   write TLB regs GT/VCS0/BCS0 (END) → release forcewake.
 * Flushing TLB before the PTE clear would leave no flush after the
 * clear, i.e. a stale-TLB window on the freed slot.
 *
 * Textbook Gen12 GGTT invalidate — gt/intel_ggtt.c guc_ggtt_invalidate():
 *   gen8_ggtt_invalidate(ggtt);              // no-op on Gen12 (below)
 *   if (CT available)  guc CT invalidate;
 *   else if (VER >= 12) write GEN12_GUC_TLB_INV_CR = INVALIDATE;
 * Our GuC CTB is not registered (SelfCfg stuck), so the MMIO fallback
 * branch is the one that applies. Distinct register from the per-engine
 * PPGTT TLB_INV_CR set in gtInvalidateTlbFull().
 *
 * gen8_ggtt_invalidate() only writes GFX_FLSH_CNTL_GEN6 when the GGTT is
 * WC-mapped (needs_wc_ggtt_mapping: GRAPHICS_VER < 11) — a no-op on
 * Gen12, so the old GFX_FLSH_CNTL writes/reads are dropped entirely.
 * The textbook calls use intel_uncore_write_fw (_fw = forcewake-held),
 * so take the wakeref explicitly like gtInvalidateTlbFull() does.
 * Plain MMIO for VD/BLT: RPL-U GT/Media IP is 12.00 (< 12.55), no MCR.
 */
bool MyIntelGPU::ggttInvalidateBegin(void) {
    if (!fRegs || !isValidRegs()) {
        return false;
    }
    /* Short retry: fwGet itself already polls ACK ~255ms per call. */
    if (!forceWakeGet() && !forceWakeGet()) {
        IOLog("GGTT inv skip (fw)\n");
        return false;
    }
    return true;
}

void MyIntelGPU::ggttInvalidateEnd(void) {
    writeReg32(GEN12_GUC_TLB_INV_CR, GEN12_GUC_TLB_INV_CR_INVALIDATE);
    writeReg32(GEN12_VD_TLB_INV_CR, 0x00010001u); /* VCS0: masked BIT(0) */
    writeReg32(GEN12_BLT_TLB_INV_CR, 1u);         /* BCS0: plain BIT(0) */
    /* Short done-poll on VD+BCS (mirrors gtInvalidateTlbFull). */
    for (int i = 0; i < 400; i++) {
        if ((readReg32(GEN12_VD_TLB_INV_CR) & 1u) && (readReg32(GEN12_BLT_TLB_INV_CR) & 1u))
            break;
        IODelay(10);
    }
    forceWakePut();
}

bool MyIntelGPU::ggttInvalidate(void) {
    if (!ggttInvalidateBegin())
        return false;
    ggttInvalidateEnd();
    return true;
}

/*
 * Gen12 per-engine TLB invalidate — gt/intel_tlb.c mmio_invalidate_full()
 * for adl_p (GT IP 12.00): the TLB_INV_CR registers are plain MMIO at
 * (same offsets as GEN12_*); only >= 12.55 (XeHP-class) steers MCR
 * GEN8_MCR_SELECTOR multicast. Request encoding per
 * intel_engine_init_tlb_invalidation(): VD/VE are
 * REG_MASKED_FIELD_ENABLE(BIT(instance)); GFX/BLT are the plain
 * BIT(instance). Wa_2207587034 (adl-p) adds GEN12_OA_TLB_INV_CR=1.
 * Done bits are read back from the primary instance (status roll-up).
 * This is the PPGTT TLB barrier — NOT the GGTT flush in
 * ggttInvalidate() above. Init-time only; never on the submit path.
 */
void MyIntelGPU::gtInvalidateTlbFull(void) {
    if (!fRegs || !isValidRegs())
        return;
    if (!forceWakeGet()) {
        IODebug("TLB: Gen12 invalidate SKIP — forcewake failed");
        return;
    }

    const bool useMcr = (fGraphicsVer >= 0xC5);
    uint32_t mcrSaved = 0;
    if (useMcr) {
        mcrSaved = readReg32(GEN8_MCR_SELECTOR);
        writeReg32(GEN8_MCR_SELECTOR, mcrSaved | GEN11_MCR_MULTICAST);
    }

    writeReg32(GEN12_GFX_TLB_INV_CR, 1u);      /* RCS0: BIT(0) plain */
    writeReg32(GEN12_BLT_TLB_INV_CR, 1u);      /* BCS0: BIT(0) plain */
    writeReg32(GEN12_VD_TLB_INV_CR, 0x00010001u); /* VCS0: masked BIT(0) */
    writeReg32(GEN12_VD_TLB_INV_CR, 0x00040004u); /* VCS2: masked BIT(2) */
    writeReg32(GEN12_VE_TLB_INV_CR, 0x00010001u); /* VECS0: masked BIT(0) */
    writeReg32(GEN12_OA_TLB_INV_CR, 1u);       /* Wa_2207587034: adl-p OA */

    if (useMcr)
        writeReg32(GEN8_MCR_SELECTOR, mcrSaved);

    /* Poll done bits (intel_tlb.c wait_for_invalidate, ~100us typ / 4ms cap). */
    uint32_t gfx = 0, blt = 0, vd = 0, ve = 0;
    for (int i = 0; i < 400; i++) {
        gfx = readReg32(GEN12_GFX_TLB_INV_CR);
        blt = readReg32(GEN12_BLT_TLB_INV_CR);
        vd = readReg32(GEN12_VD_TLB_INV_CR);
        ve = readReg32(GEN12_VE_TLB_INV_CR);
        if ((gfx & 1u) && (blt & 1u) && ((vd & 0x5u) == 0x5u) && (ve & 1u))
            break;
        IODelay(10);
    }
    IODebug("TLB: Gen12 invalidate posted (GFX=0x%X BLT=0x%X VD=0x%X VE=0x%X)", gfx, blt, vd, ve);

    forceWakePut();
}

bool MyIntelGPU::ggttInvalidateTrampoline(void *context, int phase) {
    if (!context) {
        IOLog("ggtt inv: no ctx\n");
        return false;
    }
    MyIntelGPU *self = static_cast<MyIntelGPU *>(context);
    IODebug("MyIntelGPU: [GGTT] invalidate via trampoline");
    if (phase == GGTT_INV_END) {
        self->ggttInvalidateEnd();
        return true;
    }
    return self->ggttInvalidateBegin();
}

/*
 * ─────────────────────────────────────────────────────────────────
 *  bool MyIntelGPU::ggttInitHardware(void)
 *
 * GGTT Hardware Init (Gen8+) — fills fGsm + fGttTotal
 *
 * Flow (Linux i915 — drivers/gpu/drm/i915/gt/intel_ggtt.c):
 *   1. gen8_gmch_probe(): read SNB_GMCH_CTRL (PCI config 0x50)
 *      → gen8_get_total_gtt_size(): ggms = (v>>6) & 0x7
 *        size_bytes = (1 << ggms) << 20
 *        fGttTotal (entries) = size_bytes / 8 (gen8_pte_t = 8 bytes)
 *   2. ggtt_probe_common(): GSM phys = BAR0 phys + 8MB
 *      (GTTMMADR is 16MB on Gen8+, GTTADR offset = 16MB/2)
 *   3. Map GSM as UC (needs_wc_ggtt_mapping() == false on Gen12+)
 *
 * PTE array is NOT cleared — BIOS scanout mappings must survive.
 * gemBufferFindFreeRegion() scans for zero entries before binding.
 * ─────────────────────────────────────────────────────────────────
 */
bool MyIntelGPU::detectStolenMemory(void) {
    if (fStolenBase != 0 && fStolenSize != 0) {
        return true; /* already detected (PTE-run in ggttInitHardware) */
    }

    if (!fPCIDevice || !fRegs || !isValidRegs()) {
        IODebug("Stolen: SKIP — PCI/MMIO not ready");
        return false;
    }

    /*
     * Base: GEN6_DSMBASE (MMIO 0x1080C0, 64-bit) & GEN11_BDSM_MASK [63:20].
     * i915: i915_gem_stolen.c → intel_uncore_read64(uncore, GEN6_DSMBASE).
     * translateAddress() passes 0x1080C0 through (not in trans table).
     */
    uint32_t lo = readReg32(GEN6_DSMBASE);
    uint32_t hi = readReg32(GEN6_DSMBASE + 4);
    uint64_t base = (((uint64_t)hi << 32) | lo) & GEN11_BDSM_MASK;

    /*
     * Size: SNB_GMCH_CTRL (PCI 0x50) GMS field bits [15:8].
     * i915 gen8_get_stolen_size(): GMS < 0x10 → GMS << 25 (32MB steps).
     */
    uint16_t gmchCtl = fPCIDevice->configRead16(SNB_GMCH_CTRL);
    uint32_t gms = (gmchCtl >> BDW_GMCH_GMS_SHIFT) & BDW_GMCH_GMS_MASK;
    uint64_t size = 0;
    /* i915 gen8_get_stolen_size(): GMS < 0x10 → 32MB steps; 0x10..0x1F →
     * 512MB + 128MB steps. Old code masked to 5 bits and stopped at 0x14,
     * missing GMS 0x15..0x1F. */
    if (gms < 0x10) {
        size = (uint64_t)gms << 25;
    } else if (gms < 0x20) {
        size = (512ULL << 20) + ((uint64_t)(gms - 0x10) << 27);
    }

    if (base == 0 || size < (1920 * 1080 * 4)) {
        IODebug("Stolen: WARNING — DSMBASE=0x%llX GMS=%u size=%llu MB — detection failed", base, gms, size >> 20);
        fStolenBase = 0;
        fStolenSize = 0;
        return false;
    }

    fStolenBase = base;
    fStolenSize = (uint32_t)size;
    IODebug("GGTTDBG: stolen base=%llX size=%u MB (%u b)", fStolenBase, fStolenSize >> 20, fStolenSize);
    return true;
}

bool MyIntelGPU::ggttInitHardware(void) {
    /* Idempotent: a second call would leak the first GSM map and re-zero /
     * re-scratch the GGTT under live buffers. */
    if (fGsm && fGttTotal) {
        IODebug("GGTT: already initialized (entries=%u) — skipping re-init", fGttTotal);
        return true;
    }

    if (!fPCIDevice) {
        IODebug("GGTT: SKIP — no PCI device");
        return false;
    }

    /*
     * ── Step 1: GTT size from GMCH_CTRL ──
     * Linux: gen8_gmch_probe() → gen8_get_total_gtt_size()
     */
    uint16_t gmchCtl = fPCIDevice->configRead16(SNB_GMCH_CTRL);
    uint16_t ggms = (gmchCtl >> BDW_GMCH_GGMS_SHIFT) & BDW_GMCH_GGMS_MASK;

    /* Log FIRST — the old code returned before logging when ggms==0,
     * which is why no GGTT line ever appeared in the boot log. */
    IODebug("GGTT: GMCH_CTRL=0x%04X ggms=%u", gmchCtl, ggms);

    uint32_t gttSizeBytes = 0;
    if (ggms) {
        gttSizeBytes = (1U << ggms) << 20;
    } else if (fGraphicsVer >= 12) {
        /* Gen12 fallback: GGMS==0 → assume minimum 4MB GTT.
         * (Textbook gen8_get_total_gtt_size() actually returns 0 here —
         * the 32-bit clamp is on vm.total, not this fallback. Ours is a
         * defensive 4MB assumption, never hit when GGMS=3 on this HW.) */
        IODebug("GGTT: WARNING — GGMS=0 on Gen12, assuming 4MB GTT");
        gttSizeBytes = 4U << 20;
    }

    if (gttSizeBytes == 0) {
        IODebug("GGTT: ERROR — invalid GTT size (GMCH_CTRL=0x%04X)", gmchCtl);
        return false;
    }

    fGttTotal = gttSizeBytes / GGTT_PTE_SIZE; /* PTE entries */

    /*
     * ── Step 2: GSM base = BAR0 phys + 8MB ──
     * Linux: ggtt_probe_common() → pci_resource_start(GEN4_GTTMMADR_BAR)
     *                                + gen6_gttadr_offset()  (16MB/2)
     */
    UInt32 lo = fPCIDevice->configRead32(kIOPCIConfigBaseAddress0);
    UInt32 hi = fPCIDevice->configRead32(kIOPCIConfigBaseAddress0 + 4);
    bool is64 = ((lo & 0x06) == 0x04);
    UInt64 bar0Phys = is64 ? ((static_cast<UInt64>(hi & ~0xFU) << 32) | (lo & ~0xFU)) : (lo & ~0xFU);
    UInt64 gsmPhys = bar0Phys + GEN8_GTTADR_OFFSET;

    IODebug("GGTT: GMCH_CTRL=0x%04X size=%uMB entries=%u GSM phys=0x%llX", gmchCtl, gttSizeBytes >> 20, fGttTotal,
            gsmPhys);

    /*
     * ── Step 3: Map GSM (UC — Gen12+, matching Linux ioremap) ──
     */
#if defined(kIOMapCacheInhibit)
    const IOOptionBits kGSMInhibit = kIOMapCacheInhibit;
#elif defined(kIOMapInhibitCache)
    const IOOptionBits kGSMInhibit = kIOMapInhibitCache;
#else
    const IOOptionBits kGSMInhibit = (1UL << kIOMapCacheShift);
#endif

    fGSMDesc = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(gsmPhys), gttSizeBytes,
                                                       kIODirectionInOut);
    if (!fGSMDesc) {
        IODebug("GGTT: ERROR — withPhysicalAddress failed");
        return false;
    }
    fGSMDesc->retain();

    fGSMMap = fGSMDesc->map(kIOMapAnywhere | kGSMInhibit);
    if (!fGSMMap) {
        fGSMMap = fGSMDesc->map(kIOMapAnywhere);
    }
    if (!fGSMMap) {
        IODebug("GGTT: ERROR — GSM map failed");
        fGSMDesc->release();
        fGSMDesc = NULL;
        return false;
    }

    fGsm = reinterpret_cast<volatile uint32_t *>(fGSMMap->getVirtualAddress());

    /*
     * ── Step 3b: GGTT PTE diagnostics (TEMPORARY) ──
     * gemBufferFindFreeRegion() reported "no free region" across all
     * 1M entries — impossible if the BIOS only set framebuffer PTEs.
     * Dump raw PTE values to find out whether GSM maps the real PTE
     * array. NOTE: do NOT zero the GGTT here — the active display
     * plane reads its framebuffer through the GGTT (DSPSURF is a GTT
     * offset), so clearing caused a black screen (reverted).
     */
    {
        volatile uint64_t *gsm64 = (volatile uint64_t *)fGsm;
        IODebug("GGTTDBG: fGsm=%p gttTotal=%u (0x%X)", fGsm, fGttTotal, fGttTotal);
        IODebug("GGTTDBG: PTE[0..7]   = %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX", gsm64[0],
              gsm64[1], gsm64[2], gsm64[3], gsm64[4], gsm64[5], gsm64[6], gsm64[7]);
        IODebug("GGTTDBG: PTE[2048]   = %016llX  PTE[4096]  = %016llX", gsm64[2048], gsm64[4096]);
        IODebug("GGTTDBG: PTE[65536]  = %016llX  PTE[last-4] = %016llX", gsm64[65536], gsm64[fGttTotal - 4]);
        uint32_t nonzero = 0;
        for (uint32_t i = 0; i < 65536 && i < fGttTotal; i++) {
            if (gsm64[i] != 0)
                nonzero++;
        }
        IODebug("GGTTDBG: non-zero in first 65536 PTEs = %u", nonzero);
    }

    /* ── Step 3c: Zero GGTT PTEs beyond the active framebuffer ──
     * Root cause of "no free GGTT region": the GGTT was never zeroed
     * (i915 memsets it at probe; macOS has no driver for this iGPU, so
     * the BIOS/GOP framebuffer PTE run at page 0 is followed by raw
     * stolen-DRAM garbage). gemBufferFindFreeRegion() checks pte == 0,
     * so garbage makes every entry look "used".
     *
     * We must NOT zero the whole GGTT — the active plane reads its
     * framebuffer through the GGTT (DSPSURF is a GTT offset), and
     * clearing it caused a black screen (reverted). Instead: find the
     * end of the contiguous framebuffer PTE run (pte[i] == fbBase +
     * i*0x1000 | VALID) and zero everything after it.
     */
    {
        volatile uint64_t *gsm64 = (volatile uint64_t *)fGsm;
        uint64_t fbBase = gsm64[0] & ~0xFFFULL;
        uint32_t fbEnd = 1;
        while (fbEnd < fGttTotal) {
            uint64_t pte = gsm64[fbEnd];
            uint64_t expectPhys = fbBase + ((uint64_t)fbEnd << 12);
            /* Compare the physical field + PRESENT bit only — BIOS/GOP may
             * set low flag bits (DM/PAT/lock), so an exact |1ULL match could
             * stop the scan at page 1 and zero mappings meant to survive. */
            if ((pte & ~0xFFFULL) != expectPhys || !(pte & 1ULL))
                break;
            fbEnd++;
        }
        IODebug("GGTTDBG: framebuffer PTE run ends at page %u (%u MB)", fbEnd, (fbEnd * 4) / 1024);

        /*
         * Phase 4.2 REMOVED — do NOT overwrite fStolenBase/fStolenSize here.
         * Root cause of the 7MB VRAM report: createVRAMDescriptor() runs in
         * MyIntelFramebuffer::start(), deferred to t+1s — i.e. AFTER this
         * Phase 6 code. Writing fbEnd<<12 (1920×1080×4 = 8,294,400 B = 7.91MB)
         * made the descriptor 7.91MB → VRAM,totalMB = 7. The real stolen size
         * comes from detectStolenMemory() (DSMBASE/GMS), which
         * createVRAMDescriptor's Phase 4.3 fix calls when these are still 0.
         * The PTE scan above is for GGTT zeroing only.
         */
        IODebug("GGTTDBG: fb PTE base=%llX pages=%u", fbBase, fbEnd);

        if (fbEnd > 0 && fbEnd < fGttTotal) {
            for (uint32_t i = fbEnd; i < fGttTotal; i++) {
                gsm64[i] = 0;
            }
            OSSynchronizeIO();
            IODebug("GGTTDBG: zeroed GGTT pages [%u .. %u)", fbEnd, fGttTotal);

            /* Scratch page (gt/intel_ggtt.c setup_scratch_page): cleared
             * entries point at a real page (phys|PRESENT) so prefetches
             * past freed buffers do not fault. Allocate from the range
             * just zeroed, then rewrite the range with the scratch PTE.
             * The free-region scan treats scratch-valued PTEs as free
             * (except the scratch slot itself) — see gemBufferSetScratch. */
            fScratchBuf = gemBufferCreate(GEM_PAGE_SIZE, GEM_FLAG_CPU_WRITE, (uint32_t *)fGsm, fGttTotal,
                                          (void *)fApertureVA, fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline,
                                          this);
            if (fScratchBuf && ((MyIntelGEMBuffer *)fScratchBuf)->pagesPhys) {
                fScratchPte = ((MyIntelGEMBuffer *)fScratchBuf)->pagesPhys[0] | 1ULL; /* PRESENT */
                gemBufferSetScratch(fScratchPte,
                                    ((MyIntelGEMBuffer *)fScratchBuf)->ggttOffset >> GEM_PAGE_SHIFT);
                for (uint32_t i = fbEnd; i < fGttTotal; i++) {
                    gsm64[i] = fScratchPte;
                }
                OSSynchronizeIO();
                IODebug("GGTTDBG: scratch PTE=0x%llX at ggtt=0x%X", fScratchPte,
                      ((MyIntelGEMBuffer *)fScratchBuf)->ggttOffset);
            } else {
            }
        } else {
        }
    }

    /* ── Step 4: TLB invalidate ── */
    ggttInvalidate();

    /*
     * Phase 4.4 — VRAM pool capacity = GGTT addressable memory.
     * i915 clamps vm.total to 32 bits (intel_ggtt.c:1531-1536);
     * GGMS=3 → 8MB PTE array → 1M entries → 4GB. Advertising the full
     * GGTT-addressable size is honest — the GGTT can map this much
     * system RAM. WindowServer surface safety is governed by the FB
     * descriptor (createVRAMDescriptor), which maps real stolen DRAM.
     */
    fVramPoolSize = (uint64_t)fGttTotal * GEM_PAGE_SIZE;
    if (fVramPoolSize > (4096ULL << 20)) {
        fVramPoolSize = 4096ULL << 20;
    }
    IODebug("VRAMPOOL: capacity=%llu MB (%u GTT pages) — report target %llu MB", fVramPoolSize >> 20, fGttTotal,
            fVramPoolSize >> 20);

    IODebug("GGTT: OK — fGsm=%p fGttTotal=%u", fGsm, fGttTotal);
    return true;
}

#pragma mark -
#pragma mark - CPU Cache Flush

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::clflushRange(const void *addr, size_t size)
 *
 *  CPU Cache Line Flush
 *
 * CPU buffer WB (Write-Back) cache
 * GPU (dGPU / non-LLC platform)
 *
 *  Linux: drm_clflush_virt_range():
 * - inline asm: clflush [addr]
 * - flush cache line (64 bytes)
 *
 *  x86_64 CLFLUSH instruction:
 * clflush m8 — flush cache line address
 * address-aligned cache line
 *
 * :
 * CLFLUSH serializing instruction → flush
 * memory safe barrier
 *
 * compiler barrier (OSMemoryBarrier)
 * compiler reorder
 *
 * :
 * Gen9+ iGPU LLC (Last Level Cache) CPU
 * → coherency → flush
 * FakeID PAT → flush
 *
 *    Alder Lake = has_llc=1 (LLC shared) → WB access coherenct
 * memory types (WC, UC) → flush
 *
 *  Apple Silicon (ARM64):
 * CLFLUSH — syscall cache maintenance
 *    (dc cvac / dc cvau)
 * macOS for ARM64: IODelayWriteCombined()
 *    memcpy + OSSynchronizeIO()
 * ─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::clflushRange(const void *addr, size_t size) {
    /*
     * validity
     */
    if (!addr || size == 0) {
        return;
    }

    /*
     * Align address cache line boundary (64 bytes)
     *
     * CLFLUSH cache line
     * align: flush = cache line +
     * ( flush )
     */
    uintptr_t start = (uintptr_t)addr & ~(uintptr_t)0x3F; /* align 64 */
    uintptr_t end = (uintptr_t)addr + size;

    /*
     * compiler barrier — flush
     * store commit
     */
    OSMemoryBarrier();

    /*
     * CLFLUSH cache line range
     *
     * inline assembly:
     *   "clflush (%0)" :: "r"(ptr)
     * → flush cache line address = ptr
     *
     * clflush virtual address; hardware
     * physical cache line
     */
#if defined(__x86_64__)
    for (uintptr_t ptr = start; ptr < end; ptr += 64) {
        __asm__ volatile("clflush (%0)" : : "r"(ptr) : "memory");
    }
#elif defined(__aarch64__)
    /*
     * ARM64 path ( Apple Silicon)
     *
     * syscall cache_invalidate dc cvac
     *
     * macOS kernel: flush_dcache64(addr, size, 0)
     * Apple API public
     *
     * IOMemoryDescriptor::flushProcessorCache() —
     * macOS internal
     *
     * (skeleton)
     */
    // __builtin_arm_dc(0, addr);  /* dc cvac */
#endif

    /*
     * compiler barrier flush
     * compiler store flush instruction
     */
    OSMemoryBarrier();
}

#pragma mark -
#pragma mark - Display / Panel Methods

bool MyIntelGPU::enableDisplayPowerWells(void) {
    if (!fRegs)
        return false;
    if (!forceWakeGet()) {
        IODebug("PWR_WELL: forcewake failed");
        return false;
    }
    struct WellReq {
        uint32_t reg;
        uint32_t idx;
        const char *name;
    };
    static const WellReq wells[] = {
        {HSW_PWR_WELL_CTL2, PWR_WELL_IDX_PW1, "PW1"}, /* eDP pipe/DDI well (intel_display_power_map) */
        {HSW_PWR_WELL_CTL2, PWR_WELL_IDX_PW2, "PW2"},
        {HSW_PWR_WELL_CTL2, PWR_WELL_IDX_PW_A, "PW_A"},
        {ICL_PWR_WELL_CTL_DDI2, PWR_WELL_IDX_DDI_A, "DDI_A_IO"},
        {ICL_PWR_WELL_CTL_AUX2, PWR_WELL_IDX_DDI_A, "AUX_A"},
    };
    bool ok = true;
    for (size_t w = 0; w < sizeof(wells) / sizeof(wells[0]); w++) {
        uint32_t val = readReg32(wells[w].reg);
        val |= PWR_WELL_REQ(wells[w].idx);
        writeReg32(wells[w].reg, val);
        bool locked = false;
        for (int i = 0; i < 2000; i++) {
            uint32_t cur = readReg32(wells[w].reg);
            if (cur & PWR_WELL_STATE(wells[w].idx)) {
                locked = true;
                break;
            }
            IODelay(10);
        }
        uint32_t cur = readReg32(wells[w].reg);
        IODebug("PWR_WELL %s %X=%X %s", wells[w].name, wells[w].reg, cur, locked ? "ON" : "TIMEOUT");
        if (!locked)
            ok = false;
    }
    forceWakePut();
    return ok;
}

bool MyIntelGPU::initCDCLK(void) {
    if (!fRegs)
        return false;
    if (!forceWakeGet())
        return false;

    /* Step 1: CDCLK frequency selection (0x46000 bits 27:26) — PRESERVE
     * the BIOS/Linux-programmed selection. Textbook intel_cdclk_init_hw()
     * only reads the current sel at init; intel_cdclk_set_cdclk() rewrites
     * it during a modeset that needs a different frequency. The Ubuntu
     * dump on this panel reads CDCLK_CTL=0x00780164 (sel=0, PLL locked) —
     * forcing sel=1 here would glitch the running pipe (the old code did
     * exactly that; one of the black-screen contributors). */
    uint32_t cdclk = readReg32(CDCLK_CTL);
    IODebug("CDCLK in=%X sel=%u (preserved)", cdclk, (cdclk & (uint32_t)CDCLK_FREQ_SEL_MASK) >> 26);

    /* Step 2: Enable CDCLK PLL (0x46070 bit 31) and wait for lock (bit 30) */
    uint32_t pll = readReg32(CDCLK_PLL_ENABLE);
    if (!(pll & CDCLK_PLL_ENABLE_BIT)) {
        pll |= CDCLK_PLL_ENABLE_BIT;
        writeReg32(CDCLK_PLL_ENABLE, pll);
        bool locked = false;
        for (int i = 0; i < 5000; i++) {
            uint32_t cur = readReg32(CDCLK_PLL_ENABLE);
            if (cur & CDCLK_PLL_LOCK_BIT) {
                locked = true;
                break;
            }
            IODelay(10);
        }
        if (!locked) {
            IODebug("CDCLK PLL tmo %X", readReg32(CDCLK_PLL_ENABLE));
            forceWakePut();
            return false;
        }
        IODebug("CDCLK PLL locked");
    }

    cdclk = readReg32(CDCLK_CTL);
    IODebug("CDCLK=%X", cdclk);
    forceWakePut();
    if (cdclk == 0 || cdclk == 0xFFFFFFFF) {
        IODebug("CDCLK inaccessible");
        return false;
    }
    IODebug("CDCLK preserved sel=%u PLL locked", (cdclk & (uint32_t)CDCLK_FREQ_SEL_MASK) >> 26);
    return true;
}

bool MyIntelGPU::initDPLL(void) {
    if (!fRegs)
        return false;
    if (!forceWakeGet())
        return false;

    uint32_t dpllEn = readReg32(DPLL0_ENABLE);
    IODebug("DPLL0 in=%X", dpllEn);

    /* Step 1: Check if already locked */
    if ((dpllEn & DPLL_ENABLE_BIT) && (dpllEn & DPLL_LOCK_BIT)) {
        IODebug("DPLL0 already locked");
        forceWakePut();
        return true;
    }

    /* Steps 2-4 (old code): hardcoded CFGCR0=0x1B000000 / CFGCR1=0x00800000
     * + force-enable. WRONG on this silicon: the Ubuntu dump reads
     * CFGCR0=0x018001D4 / CFGCR1=0x00002644 with DPLL0_ENABLE=0x00000000
     * while pipe A is actively scanning out — the eDP port clock here is
     * NOT driven by DPLL0 (combo-PHY PLL owns it), so force-enabling
     * DPLL0 with invented CFGCR values only fights the BIOS PHY config.
     * Textbook icl_get_hw_state() reads DPLL_ENABLE/CFGCRs at init and
     * writes them only when reconfiguring for a new port clock during
     * modeset. Preserve + log is the init-correct behavior. */
    IODebug("DPLL0 preserved ENABLE=%X CFGCR0=%X CFGCR1=%X", dpllEn, readReg32(DPLL0_CFGCR0),
            readReg32(DPLL0_CFGCR1));
    forceWakePut();
    return true;
}

bool MyIntelGPU::initDDI(void) {
    if (!fRegs)
        return false;
    IODebug("=== DDI Init ===");
    if (!forceWakeGet())
        return false;
    uint32_t pw = readReg32(HSW_PWR_WELL_CTL2);
    if (!(pw & PWR_WELL_STATE(PWR_WELL_IDX_PW_A))) {
        IODebug("DDI abort PW_A off %X", pw);
        forceWakePut();
        return false;
    }
    uint32_t cdclk = readReg32(CDCLK_CTL);
    if (cdclk == 0 || cdclk == 0xFFFFFFFF) {
        IODebug("DDI abort CDCLK %X", cdclk);
        forceWakePut();
        return false;
    }
    // Gen12 signal levels live in combo PHY A (0x162000+), NOT DDI_BUF_TRANS —
    // i915 has_buf_trans_select() = DISPLAY_VER < 10. Read-only probe: BIOS owns these.
    uint32_t txDw5 = readReg32(ICL_PORT_TX_DW5_GRP_A);
    uint32_t txDw2 = readReg32(ICL_PORT_TX_DW2_LN0_A);
    IODebug("PHY A DW5=%X DW2=%X", txDw5, txDw2);
    // DDI_BUF_TRANS is Gen9-only (has_buf_trans_select() = ver < 10): the
    // old same-value RMW writes here were dropped by HW on Gen12. Read-only
    // probe instead: log the fixed PHY readback + DDI_BUF_CTL_A state
    // (dump: 0x80000002 = enabled). icl_ddi_enable() rewrites DDI_BUF_CTL
    // only during a modeset that owns the port — we never modeset, the
    // BIOS/IONDRV enable stands. Preserve + log.
    IODebug("DDI_BUF_CTL_A=0x%08X (preserved)", readReg32(DDI_A_BASE + 0x600));
    forceWakePut();
    IODebug("DDI init ok (preserve)");
    return true;
}

/* Textbook wait_panel_status (intel_pps.c): poll (PP_STATUS & mask) == value
 * with a 5s budget; 1ms steps instead of the textbook 10us busy poll. */
static bool waitPpsStatus(MyIntelGPU *gpu, uint32_t mask, uint32_t value, const char *what) {
    for (int i = 0; i < 5000; i++) {
        if ((gpu->readReg32(PP_STATUS) & mask) == value)
            return true;
        IODelay(1000);
    }
    IODebug("PPS: timeout waiting %s (PP_STATUS=0x%08X)", what, gpu->readReg32(PP_STATUS));
    return false;
}

bool MyIntelGPU::panelPowerOn(void) {
    if (!fRegs)
        return false;
    uint32_t ppStat = readReg32(PP_STATUS);
    IODebug("PP_STATUS = 0x%08X", ppStat);
    /* PPS delays/divisor are VBT-derived (intel_pps.c intel_pps_init
     * programs them from the VBT power-sequence block). BIOS already
     * programmed them on this panel and there is no VBT parser here, so
     * they are read + logged + PRESERVED — inventing delays risks panel
     * sequencing damage. */
    IODebug("PP_ON_DELAYS=%08X PP_OFF_DELAYS=%08X PP_DIVISOR=%08X (preserved)", readReg32(PP_ON_DELAYS),
            readReg32(PP_OFF_DELAYS), readReg32(PP_DIVISOR));
    if (ppStat & PP_STATUS_ON_BIT) {
        IODebug("Panel power already on (PP_ON) — no write");
        return true;
    }
    /* wait_panel_power_cycle (intel_pps.c:693): sequencer must be idle-off
     * (PP_ON=0, SEQ=NONE, cycle-delay inactive, state OFF_IDLE) before
     * re-asserting power. The VBT time-based cycle delay is not tracked
     * (delays are BIOS-preserved, no VBT parser) — the HW cycle-delay bit in
     * this mask covers the sequencer side. */
    (void)waitPpsStatus(this,
                        PP_STATUS_ON_BIT | PP_SEQUENCE_MASK | PP_CYCLE_DELAY_ACTIVE_BIT | PP_SEQUENCE_STATE_MASK,
                        PP_SEQ_STATE_OFF_IDLE, "power-cycle idle");
    /* intel_pps_on_unlocked(): unlock + PANEL_POWER_ON | PANEL_POWER_RESET,
     * posting read, then wait for the sequencer to reach ON. */
    uint32_t ppCtl = (readReg32(PP_CONTROL) & 0xFFFFu) | PANEL_UNLOCK_REGS_VAL | PANEL_POWER_RESET_BIT |
                     PANEL_POWER_ON_BIT;
    writeReg32(PP_CONTROL, ppCtl);
    (void)readReg32(PP_CONTROL); /* posting read */
    /* wait_panel_on: PP_ON set + sequencer NONE + state ON_IDLE — checking
     * PP_ON alone could return mid-sequence. */
    bool on = waitPpsStatus(this, PP_STATUS_ON_BIT | PP_SEQUENCE_MASK | PP_SEQUENCE_STATE_MASK,
                            PP_STATUS_ON_BIT | PP_SEQ_STATE_ON_IDLE, "panel on");
    IODebug("Panel power on %s (PP_STATUS=0x%08X)", on ? "ON" : "TIMEOUT", readReg32(PP_STATUS));
    return on;
}

bool MyIntelGPU::initBacklight(void) {
    if (!fRegs)
        return false;
    /* RPL uses the BXT backlight block at 0xC8250 (intel_backlight_regs.h:
     * BXT_BLC_PWM_CTL1/FREQ1/DUTY1 = 0xC8250/0xC8254/0xC8258). The old code
     * used the ICL PCH offset 0x48250 expecting translateAddress() to map
     * it into the 0xC8000 window — but on native Gen12 (fFakeGen>=12)
     * translateAddress is pass-through, so every backlight write landed
     * on the dead 0x48250 (dump reads 0 there) and did nothing. */
    uint32_t pwm = readReg32(RPL_BLC_PWM_CTL);
    IODebug("BLC_PWM_CTL(RPL) = 0x%08X FREQ=%08X DUTY=%08X", pwm, readReg32(RPL_BLC_PWM_FREQ_CTL),
            readReg32(RPL_BLC_PWM_DATA));
    pwm |= 0x80000000; /* BXT_BLC_PWM_ENABLE */
    writeReg32(RPL_BLC_PWM_CTL, pwm);
    IODebug("Backlight PWM enabled");
    return true;
}

bool MyIntelGPU::setPanelBrightness(uint32_t brightnessPercent) {
    if (!fRegs || !isValidRegs())
        return false;
    if (brightnessPercent > 100)
        brightnessPercent = 100;

    uint32_t pwmCtl = readReg32(RPL_BLC_PWM_CTL);
    pwmCtl |= 0x80000000; /* BXT_BLC_PWM_ENABLE */
    writeReg32(RPL_BLC_PWM_CTL, pwmCtl);

    /* Duty is freq-relative (bxt_setup_backlight: pwm_level_max = FREQ reg;
     * bxt_set_backlight writes the raw level). The old code wrote a
     * 0..0xFFFF duty into ctl+4 — which on RPL is the FREQ register. */
    uint32_t freq = readReg32(RPL_BLC_PWM_FREQ_CTL);
    if (freq == 0) {
        IODebug("setPanelBrightness: FREQ=0 (BIOS/VBT owns it) — duty preserved");
        return false;
    }
    uint32_t dutyVal = (freq * brightnessPercent) / 100;
    writeReg32(RPL_BLC_PWM_DATA, dutyVal);

    IODebug("setPanelBrightness: %u%% (duty=%u freq=%u)", brightnessPercent, dutyVal, freq);
    return true;
}

uint32_t MyIntelGPU::getPanelBrightness(void) {
    if (!fRegs || !isValidRegs())
        return 80;
    uint32_t freq = readReg32(RPL_BLC_PWM_FREQ_CTL);
    if (freq == 0)
        return 80;
    uint32_t dutyVal = readReg32(RPL_BLC_PWM_DATA);
    uint32_t percent = (dutyVal * 100) / freq;
    return (percent > 100) ? 100 : percent;
}

void MyIntelGPU::dumpDisplayStatus(void) {
    if (!fRegs)
        return;
    IODebug("=== Display Status Dump ===");
    IODebug("  PP_STATUS  = 0x%08X", readReg32(PP_STATUS));
    IODebug("  PP_CONTROL = 0x%08X", readReg32(PP_CONTROL));
    IODebug("  CDCLK_CTL  = 0x%08X", readReg32(CDCLK_CTL));
    IODebug("  DPLL0_EN   = 0x%08X", readReg32(DPLL0_ENABLE));
    IODebug("  PIPESRC_A    = 0x%08X (0x6001C)", readReg32(TRANSCODER_A_BASE + 0x1C));
    IODebug("  PIPE_CONF_A  = 0x%08X (0x70008)", readReg32(0x70008));
    IODebug("  TRANS_CONF_A = 0x%08X (0x60008)", readReg32(TRANSCODER_A_BASE + 0x08));
    IODebug("  RPL PWM CTL = 0x%08X FREQ=%08X DUTY=%08X", readReg32(RPL_BLC_PWM_CTL),
            readReg32(RPL_BLC_PWM_FREQ_CTL), readReg32(RPL_BLC_PWM_DATA));
    uint32_t fakeDw = readReg32(PCH_DISPLAY_BASE_FAKE);
    uint32_t realDw = readReg32(PCH_DISPLAY_BASE_REAL);
    IODebug("  PCH fake 0x%04X = 0x%08X", PCH_DISPLAY_BASE_FAKE, fakeDw);
    IODebug("  PCH real 0x%04X = 0x%08X", PCH_DISPLAY_BASE_REAL, realDw);
    /* Plane 1A scanout registers (Gen9 SKL+ layout) */
    IODebug("  PLANE_CTL_1A   = 0x%08X (0x70180)", readReg32(0x70180));
    IODebug("  PLANE_OFFSET_1A= 0x%08X (0x70184)", readReg32(0x70184));
    IODebug("  PLANE_STRIDE_1A= 0x%08X (0x70188)", readReg32(0x70188));
    IODebug("  PLANE_POS_1A   = 0x%08X (0x7018C)", readReg32(0x7018C));
    IODebug("  PLANE_SIZE_1A  = 0x%08X (0x70190)", readReg32(0x70190));
    IODebug("  PLANE_SURF_1A  = 0x%08X (0x7019C) <- scanout GGTT page", readReg32(0x7019C));
    IODebug("  PLANE_SURFLIVE = 0x%08X (0x701AC) <- hw committed surf", readReg32(0x701AC));
    IODebug("===========================");
}

void MyIntelGPU::snapshotDisplayState(void) {
    if (!fRegs || !isValidRegs())
        return;
    fSavedPlaneCtl = readReg32(PLANE_A_BASE + PLANE_CTL_OFFSET);
    fSavedPlaneStride = readReg32(PLANE_A_BASE + PLANE_STRIDE_OFFSET);
    fSavedPlaneSize = readReg32(PLANE_A_BASE + PLANE_SIZE_OFFSET);
    fSavedPlaneSurf = readReg32(PLANE_A_BASE + PLANE_SURF_OFFSET);
    fSavedPipeConf = readReg32(PIPE_A_BASE + 0x244);
    fSavedTransConf = readReg32(TRANSCODER_A_BASE + 0x1C);
    fPlaneSnapshotValid = true;
    IODebug("Display snapshot: CTL=%X STRIDE=%X SIZE=%X SURF=%X PIPE=%X TRANS=%X", fSavedPlaneCtl, fSavedPlaneStride,
            fSavedPlaneSize, fSavedPlaneSurf, fSavedPipeConf, fSavedTransConf);
}

void MyIntelGPU::dumpDelayedDisplayState(void) {
    if (!fRegs || !isValidRegs())
        return;
    uint32_t ctl = readReg32(PLANE_A_BASE + PLANE_CTL_OFFSET);
    uint32_t surf = readReg32(PLANE_A_BASE + PLANE_SURF_OFFSET);
    IODebug("Plane 1A after takeover: ENABLE=%s SURF=0x%08X", (ctl & 0x80000000) ? "YES" : "NO (DISABLED)", surf);
    if (fPlaneSnapshotValid) {
        IODebug("Compare: CTL %X>%X SURF %X>%X PIPE %X>%X TRANS %X>%X", fSavedPlaneCtl, ctl, fSavedPlaneSurf, surf,
                fSavedPipeConf, readReg32(PIPE_A_BASE + 0x244), fSavedTransConf, readReg32(TRANSCODER_A_BASE + 0x1C));
        if ((fSavedPlaneCtl & 0x80000000) && !(ctl & 0x80000000)) {
            IODebug(">>> PLANE 1A disabled after WS takeover");
        } else if ((fSavedPlaneCtl & 0x80000000) && (ctl & 0x80000000)) {
            IODebug(">>> Plane 1A still enabled — desktop elsewhere");
        }
        if (fSavedPipeConf != readReg32(PIPE_A_BASE + 0x244)) {
            IODebug(">>> PIPE_CONF_A CHANGED (0x%08X → 0x%08X) — pipe was reprogrammed", fSavedPipeConf,
                    readReg32(PIPE_A_BASE + 0x244));
        }
    }
}

/* Workloop-gated arm — safe to call from start() (non-workloop context).
 * setTimeoutMS: 10000 ms = 10 s (setTimeout() default scale is NANOSECONDS —
 * 10^7 ns = 10 ms, a real bug in 2.0.209). */
IOReturn MyIntelGPU::sDelayedDumpArmAction(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3) {
    MyIntelGPU *me = OSDynamicCast(MyIntelGPU, owner);
    if (me && me->fDelayedDumpTimer) {
        me->fDelayedDumpTimer->setTimeoutMS(10000);
    }
    return kIOReturnSuccess;
}

/* Mission C — honest EDID passthrough: place real Acer panel EDID on the
 * live display node (.Display_boot/display0/AppleDisplay*) so IODisplay/
 * ColorSync build a real profile instead of the FFFFFFFF fallback.
 * NOTE: node name carries suffix (AppleDisplay-<vendor>-<regid>) —
 * match by PREFIX, not equality. */
#if MYINTEL_THIN_BRIDGE
/* Thin build has no MyIntelFramebuffer: the native IONDRV display chain is
 * the only place WindowServer can read panel identity from. Set every key
 * IODisplay consumes, including the explicit product name. */
static void setThinDisplayIdentity(IORegistryEntry *node, OSData *edidData, OSData *flagsData) {
    if (!node)
        return;
    node->setProperty("IODisplayEDID", edidData);
    if (flagsData)
        node->setProperty("IODisplayConnectFlags", flagsData);

    OSNumber *vid = OSNumber::withNumber((uint32_t)0x2C82, 32);
    OSNumber *pid = OSNumber::withNumber((uint32_t)0x0924, 32);
    OSString *name = OSString::withCString("KD156N2930A02");
    if (vid) {
        node->setProperty("DisplayVendorID", vid);
        vid->release();
    }
    if (pid) {
        node->setProperty("DisplayProductID", pid);
        pid->release();
    }
    if (name) {
        node->setProperty("DisplayProductName", name);
        name->release();
    }
}
#endif

bool MyIntelGPU::injectEDIDOnce(void) {
    /* Real panel EDID: KDB0924 / KD156N2930A02 (15.3\" 1920x1080 DP).
     * Source: Windows registry dump via Extract-EDID.ps1 2026-08-24.
     * D4 tag is 0xFC (monitor name), not 0xFE (ASCII string): CoreDisplay only
     * reads a display name from 0xFC, so 0xFE leaves System Profiler showing
     * the generic "Display". Checksum recomputed 0x01 → 0x03 (-2 from tag). */
    static const UInt8 edid[128] = {
        0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x2C, 0x82, 0x24, 0x09, 0x00, 0x00, 0x00, 0x00,
        0x27, 0x22, 0x01, 0x04, 0xA5, 0x22, 0x13, 0x78, 0x02, 0x4B, 0x3D, 0x8F, 0x5C, 0x59, 0x91, 0x25,
        0x15, 0x4F, 0x54, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x2A, 0x36, 0x80, 0xA0, 0x70, 0x38, 0x1F, 0x40, 0x30, 0x20,
        0x35, 0x00, 0x58, 0xC2, 0x10, 0x00, 0x00, 0x1A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1A, 0x00, 0x00, 0x00, 0xFE, 0x00, 0x4B,
        0x44, 0x31, 0x35, 0x36, 0x4E, 0x32, 0x39, 0x33, 0x30, 0x41, 0x30, 0x36, 0x00, 0x00, 0x00, 0xFC,
        0x00, 0x4B, 0x44, 0x31, 0x35, 0x36, 0x4E, 0x32, 0x39, 0x33, 0x30, 0x41, 0x30, 0x32, 0x00, 0x03};

#if MYINTEL_THIN_BRIDGE
    if (fEdidLegacyDone)
        return true;
    OSData *edidData = OSData::withBytes(edid, sizeof(edid));
    if (!edidData)
        return false;
    const UInt8 connFlags[] = {0x00, 0x00, 0x08, 0x00}; /* 0x800 LE */
    OSData *flagsData = OSData::withBytes(connFlags, sizeof(connFlags));
    bool done = false;

    IORegistryEntry *display0 = NULL;
    const char *fbPaths[2] = {"IOService:/AppleACPIPlatformExpert/PC00/AppleACPIPCI/IGPU@2/.Display_boot/display0",
                              "IOService:/AppleACPIPlatformExpert/PC00/AppleACPIPCI/GFX0@2/.Display_boot/display0"};
    for (int i = 0; i < 2 && !display0; i++)
        display0 = IORegistryEntry::fromPath(fbPaths[i], gIOServicePlane);
    if (display0) {
        setThinDisplayIdentity(display0, edidData, flagsData);
        IORegistryIterator *childIter = IORegistryIterator::iterateOver(display0, gIOServicePlane);
        if (childIter) {
            IORegistryEntry *child;
            childIter->reset();
            while ((child = childIter->getNextObject()) != NULL) {
                const char *nm = child->getName(gIOServicePlane);
                if (nm && strncmp(nm, "AppleDisplay", 12) == 0)
                    setThinDisplayIdentity(child, edidData, flagsData);
            }
            childIter->release();
        }
        display0->release();
        done = true;
    }

    if (!done) {
        IORegistryEntry *prov = getProvider();
        IORegistryIterator *iter =
            prov ? IORegistryIterator::iterateOver(prov, gIOServicePlane, kIORegistryIterateRecursively) : NULL;
        if (iter) {
            IORegistryEntry *obj = NULL;
            iter->reset();
            while ((obj = iter->getNextObject()) != NULL) {
                const char *nm = obj->getName(gIOServicePlane);
                if (nm && strncmp(nm, "AppleDisplay", 12) == 0) {
                    setThinDisplayIdentity(obj, edidData, flagsData);
                    done = true;
                    break;
                }
            }
            iter->release();
        }
    }

    if (flagsData)
        flagsData->release();
    edidData->release();
    if (done) {
        fEdidLegacyDone = true;
        if (fEdidTimer)
            fEdidTimer->cancelTimeout();
    }
    return done;
#else
#if !MYINTEL_THIN_BRIDGE
    /* Fast path: once the live legacy display node is known-good, avoid
     * repeated registry scans on every timer/notifier callback. Strategy 3
     * (our late FB chain) still runs below until satisfied. */
    if (fEdidLegacyDone) {
        bool oursDone = false;
        if (fDisplayFramebuffer) {
            OSData *edidData = OSData::withBytes(edid, sizeof(edid));
            if (edidData) {
                IORegistryIterator *ourIter = IORegistryIterator::iterateOver(fDisplayFramebuffer, gIOServicePlane);
                uint32_t kids = 0;
                uint32_t missing = 0;
                if (ourIter) {
                    IORegistryEntry *obj = NULL;
                    ourIter->reset();
                    while ((obj = ourIter->getNextObject()) != NULL) {
                        kids++;
                        if (!obj->getProperty("IODisplayEDID")) {
                            obj->setProperty("IODisplayEDID", edidData);
                            OSNumber *vid = OSNumber::withNumber((uint32_t)0x2C82, 32);
                            OSNumber *pid = OSNumber::withNumber((uint32_t)0x0924, 32);
                            if (vid) {
                                obj->setProperty("DisplayVendorID", vid);
                                vid->release();
                            }
                            if (pid) {
                                obj->setProperty("DisplayProductID", pid);
                                pid->release();
                            }
                            missing++;
                            if (fEdidDebug)
                                IOLog("EDID ours %s\n",
                                      obj->getName(gIOServicePlane));
                        }
                    }
                    ourIter->release();
                }
                oursDone = (kids > 0 && missing == 0);
                if (fEdidDebug && kids == 0)
                    IOLog("EDID nr %u\n", kids);
                edidData->release();
            }
        } else {
            oursDone = true;
        }
        bool done = (fEdidLegacyDone && oursDone);
        if (done && fEdidTimer)
            fEdidTimer->cancelTimeout();
        return done;
    }
#endif


    OSData *edidData = OSData::withBytes(edid, sizeof(edid));
    if (!edidData)
        return false;

    bool legacyDone = false;
    bool oursDone = false;

    /* Strategy 1: Navigate directly to .Display_boot/display0.
     * Node name differs across boots/OC configs (GFX0@2 vs IGPU@2) —
     * try both, first hit wins. */
    IORegistryEntry *display0 = NULL;
    const char *fbPaths[2] = {"IOService:/AppleACPIPlatformExpert/PC00/AppleACPIPCI/IGPU@2/.Display_boot/display0",
                              "IOService:/AppleACPIPlatformExpert/PC00/AppleACPIPCI/GFX0@2/.Display_boot/display0"};
    for (int i = 0; i < 2 && !display0; i++)
        display0 = IORegistryEntry::fromPath(fbPaths[i], gIOServicePlane);
    /* WindowServer reads both size AND connection type from IODisplayConnect:
     * building-in (kIOConnectionBuiltIn = 0x800) tells CoreDisplay this is an
     * internal panel, so it picks the physical size (34x19cm) from the EDID
     * detailed timing descriptor instead of the 72 DPI fallback (677mm).
     * Without the flag the panel is treated as an external display and the
     * size is ignored -> 30.6" forever. (Boot 06:21/06:31 proof: EDID landed
     * on IODisplayConnect but flags stayed <00000000>.) */
    const UInt8 connFlags[] = {0x00, 0x00, 0x08, 0x00}; /* 0x800 LE */
    OSData *flagsData = OSData::withBytes(connFlags, sizeof(connFlags));
    if (display0) {
        display0->setProperty("IODisplayEDID", edidData);
        if (flagsData)
            display0->setProperty("IODisplayConnectFlags", flagsData);
        OSNumber *vid = OSNumber::withNumber((uint32_t)0x2C82, 32);
        OSNumber *pid = OSNumber::withNumber((uint32_t)0x0924, 32);
        if (vid) {
            display0->setProperty("DisplayVendorID", vid);
            vid->release();
        }
        if (pid) {
            display0->setProperty("DisplayProductID", pid);
            pid->release();
        }

        /* Also set on AppleDisplay child if present */
        IORegistryIterator *childIter = IORegistryIterator::iterateOver(display0, gIOServicePlane);
        if (childIter) {
            IORegistryEntry *child;
            childIter->reset();
            while ((child = childIter->getNextObject()) != NULL) {
                child->setProperty("IODisplayEDID", edidData);
                if (flagsData)
                    child->setProperty("IODisplayConnectFlags", flagsData);
            }
            childIter->release();
        }

        display0->release();
        legacyDone = true;
    }

    /* Strategy 2: Fallback — recurse OUR OWN provider subtree (PCI GFX nub).
     * .Display_boot/display0/AppleDisplay are descendants of that nub.
     * Global-plane iteration never reaches these deep IONDRV nodes. */
    if (!legacyDone) {
        IORegistryEntry *prov = getProvider();
        IORegistryIterator *iter =
            prov ? IORegistryIterator::iterateOver(prov, gIOServicePlane, kIORegistryIterateRecursively) : NULL;
        bool injected = false;
        if (iter) {
            IORegistryEntry *obj = NULL;
            iter->reset();
            while ((obj = iter->getNextObject()) != NULL) {
                const char *nm = obj->getName(gIOServicePlane);
                if (nm && strncmp(nm, "AppleDisplay", 12) == 0) {
                    obj->setProperty("IODisplayEDID", edidData);
                    if (flagsData)
                        obj->setProperty("IODisplayConnectFlags", flagsData);
                    OSNumber *vid = OSNumber::withNumber((uint32_t)0x2C82, 32);
                    OSNumber *pid = OSNumber::withNumber((uint32_t)0x0924, 32);
                    if (vid) {
                        obj->setProperty("DisplayVendorID", vid);
                        vid->release();
                    }
                    if (pid) {
                        obj->setProperty("DisplayProductID", pid);
                        pid->release();
                    }
                    injected = true;
                    legacyDone = true;
                    break;
                }
            }
            iter->release();
        }
        if (!injected && fEdidDebug)
            IOLog("EDID no AppleDisp\n");
    }

   /* Strategy 3: OUR late-registered chain — display0 under
     * MyIntelFramebuffer appears ~t+30s via deferred start; keep
     * rescheduling until it exists and carries our panel EDID. */
#if !MYINTEL_THIN_BRIDGE
    if (fDisplayFramebuffer) {
        IORegistryIterator *ourIter = IORegistryIterator::iterateOver(fDisplayFramebuffer, gIOServicePlane);
        uint32_t kids = 0;
        uint32_t missing = 0;
        if (ourIter) {
            IORegistryEntry *obj = NULL;
            ourIter->reset();
            while ((obj = ourIter->getNextObject()) != NULL) {
                kids++;
                if (!obj->getProperty("IODisplayEDID")) {
                    obj->setProperty("IODisplayEDID", edidData);
                    OSNumber *vid = OSNumber::withNumber((uint32_t)0x2C82, 32);
                    OSNumber *pid = OSNumber::withNumber((uint32_t)0x0924, 32);
                    if (vid) {
                        obj->setProperty("DisplayVendorID", vid);
                        vid->release();
                    }
                    if (pid) {
                        obj->setProperty("DisplayProductID", pid);
                        pid->release();
                    }
                    missing++;
                }
            }
            ourIter->release();
        }
        oursDone = (kids > 0 && missing == 0);
    } else {
        oursDone = false;
    }
#else
    oursDone = true;
#endif

    edidData->release();
    if (flagsData)
        flagsData->release();
    if (legacyDone)
        fEdidLegacyDone = true;
#if !MYINTEL_THIN_BRIDGE
    bool done = legacyDone && (!fDisplayFramebuffer || oursDone);
#else
    bool done = legacyDone && oursDone;
#endif
    if (done && fEdidTimer)
        fEdidTimer->cancelTimeout();
    return done;
#endif
}

bool MyIntelGPU::sEdidPublished(void *target, void *refCon, IOService *newService, IONotifier *notifier) {
    (void)refCon;
    (void)newService;
    (void)notifier;
    MyIntelGPU *self = OSDynamicCast(MyIntelGPU, (OSObject *)target);
    if (!self || self->fStopping) {
        return true;
    }
    bool done = self->injectEDIDOnce();
    if (done && self->fEdidTimer)
        self->fEdidTimer->cancelTimeout();
    return true;
}

void MyIntelGPU::sEdidTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    MyIntelGPU *self = OSDynamicCast(MyIntelGPU, owner);
    if (!self || self->fStopping)
        return;

    /* Retry loop — inject whenever the live AppleDisplay node is reachable.
     * Boot-time WindowServer enumerates the display within the first ~20s,
     * so the FIRST successful injection must happen before then or macOS
     * caches the 72 DPI fallback size (677mm) for the whole session.
     * Re-arm every 0.5s so a late-born .Display_boot/display0 node is still
     * caught — WindowServer only allows a ~1.5s window between node birth
     * and size lock-in (boot evidence 06:21/06:31: inject lost by 0.3-0.9s). */
    if (self->injectEDIDOnce()) {
        if (sender)
            sender->cancelTimeout();
        return;
    }
    if (++self->fEdidRetries < kEdidMaxRetries) {
        if (sender)
            sender->setTimeoutMS(500);
        return;
    }

    if (sender)
        sender->cancelTimeout();
}

void MyIntelGPU::armEDIDPassthrough(void) {
    if (fEdidTimer) {
        IOLog("EDID arm\n");
        return;
    }
    fEdidDebug = false;

    fEdidTimer = IOTimerEventSource::timerEventSource(this, &MyIntelGPU::sEdidTimerFired);
    if (!fEdidTimer) {
        IOLog("EDID tmr fail\n");
        return;
    }
    IOWorkLoop *wl = getWorkLoop();
    if (!wl || wl->addEventSource(fEdidTimer) != kIOReturnSuccess) {
        IOLog("EDID src fail\n");
        fEdidTimer->release();
        fEdidTimer = NULL;
        return;
    }
    fEdidTimer->setTimeoutMS(1000);
    fEdidRetries = 0;
    fEdidLegacyDone = false;
    fEdidNotifier = addMatchingNotification(gIOFirstPublishNotification, serviceMatching("AppleDisplay"),
                                            &MyIntelGPU::sEdidPublished, this);
}

void MyIntelGPU::armPlaneSelfTest(void) {
    return;
}

void MyIntelGPU::sPlaneTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    MyIntelGPU *self = OSDynamicCast(MyIntelGPU, owner);
    if (!self || self->fStopping)
        return;
    if (!self->isValidRegs() || !self->fGsm || !self->fGttTotal) {
        IOLog("pl no ggtt\n");
        return;
    }

    /* One-shot: flip plane 1A to our own GEM-backed framebuffer.
     * programPlane() fills solid blue + clflush + snapshots saved regs. */
    if (!self->fPlaneTestBuf) {
        self->fPlaneTestBuf =
            gemBufferCreate(12 * 1024 * 1024, 0, (uint32_t *)self->fGsm, self->fGttTotal, (void *)self->fApertureVA,
                            self->fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, self);
    }
    if (!self->fPlaneTestBuf) {
        IOLog("pl alloc fail\n");
        return;
    }

    bool ok = self->programPlane(self->fPlaneTestBuf);
}

bool MyIntelGPU::flipPlaneTo(MyIntelGEMBuffer *buf) {
    if (!buf || buf->magic != GEM_BUFFER_MAGIC || !buf->ggttOffset || !buf->cpuAddr)
        return false;
    if (!fRegs || !isValidRegs())
        return false;
    /* Plane already enabled+configured by programPlane(); a double-buffer
     * flip only retargets SURF. No CTL/STRIDE/SIZE writes, no re-snapshot
     * (re-snapshotting would record OUR OWN registers as "saved" state). */
    clflushRange(buf->cpuAddr, 8294400);
    writeReg32(PLANE_A_BASE + PLANE_SURF_OFFSET, buf->ggttOffset);

    /* Poll >=2 vblank periods (16.7ms @60Hz): a SURF write landing right
     * after a vblank commits up to 16.7ms later — 3.4ms reported false miss
     * even though the frame visibly latched. */
    uint32_t live = 0;
    for (int i = 0; i < 2600; i++) {
        IODelay(10);
        live = readReg32(PLANE_A_BASE + PLANE_SURFLIVE_OFFSET);
        if ((live & ~0xFFFU) == (buf->ggttOffset & ~0xFFFU))
            return true;
    }
    IODebug("MyIntelGPU: [flip] NOT-LATCHED live=0x%08X want=0x%08X", live, buf->ggttOffset);
    return false;
}

void MyIntelGPU::armFlipTest(void) {
    return;
}

void MyIntelGPU::sFlipTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    MyIntelGPU *self = OSDynamicCast(MyIntelGPU, owner);
    if (!self || self->fStopping)
        return;

    /* First flip goes through programPlane() to enable/configure the plane
     * and snapshot the IONDRV registers; subsequent flips are SURF-only. */
    MyIntelGEMBuffer *buf = self->fFlipBufs[self->fFlipIdx];
    bool ok = (self->fFlipCount == 0) ? self->programPlane(buf) : self->flipPlaneTo(buf);
    if (!ok && self->fFlipCount > 0) {
        /* Keep alternating anyway — transient latch misses happen when the
         * vblank window is tight; aborting on first miss hides real stats. */
        IODebug("MyIntelGPU: [flip] flip #%u miss", self->fFlipCount);
    }
    self->fFlipIdx ^= 1;
    self->fFlipCount++;

    if (self->fFlipCount >= 60) {
        sender->cancelTimeout();
        return;
    }
    sender->setTimeoutMS(500);
}

void MyIntelGPU::armBridgeMirror(void) {
    return;
}

bool MyIntelGPU::ensureAccelBridgeBuffer(void) {
    if (fBridgeBuf)
        return true;

    fBridgeBuf = gemBufferCreate(12 * 1024 * 1024, 0, (uint32_t *)fGsm, fGttTotal, (void *)fApertureVA,
                                 fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, this);
    if (!fBridgeBuf) {
        IOLog("br alloc fail\n");
        return false;
    }

    const bool ok = programPlane(fBridgeBuf, false);
    return ok;
}

#if !MYINTEL_THIN_BRIDGE
bool MyIntelGPU::createAcceleratorNode(uint32_t mode) {
    if (fAccelerator)
        return true; /* already up */

    IODebug("Phase 6c: Creating MyIntelAccelerator (mode=%u)", mode);
    fAccelerator = MyIntelAccelerator::withGPU(this, mode);
    if (!fAccelerator) {
        IOLog("6c no gpu\n");
        return false;
    }
    IOService *accelParent = (mode == kMyIntelAccelAttachUnderPCI) ? (IOService *)fPCIDevice : (IOService *)this;
    if (!accelParent || !fAccelerator->attachToParent(accelParent, gIOServicePlane)) {
        IOLog("6c attach fail\n");
        fAccelerator->release();
        fAccelerator = NULL;
        return false;
    }
    if (!fAccelerator->start(accelParent)) {
        IOLog("6c start fail\n");
        fAccelerator->detachFromParent(accelParent, gIOServicePlane);
        fAccelerator->release();
        fAccelerator = NULL;
        return false;
    }
    IODebug("Phase 6c: MyIntelAccelerator registered");
    return true;
}
#endif

#if MYINTEL_THIN_BRIDGE
bool MyIntelGPU::accelStepAlloc(uint32_t mode) {
    (void)mode;
    return false;
}

bool MyIntelGPU::accelStepAttach(uint32_t parentSel) {
    (void)parentSel;
    return false;
}

bool MyIntelGPU::accelStepStart(void) {
    return false;
}
#else
/* ── Phase B step-machine: split adoption into freeze-safe micro-steps ──
 * Round-1 lesson (timer one-shot): attach+start while WS renders = IOKit
 * gate deadlock, system-wide freeze. Stepping lets us observe between each
 * dangerous transition and stop at the exact failing stage. */
bool MyIntelGPU::accelStepAlloc(uint32_t mode) {
    if (fAccelerator) {
        IODebug("accelStepAlloc: node already live");
        return true;
    }
    if (fAccelStepObj)
        return true; /* already allocated */
    fAccelStepMode = mode;
    fAccelStepObj = MyIntelAccelerator::withGPU(this, mode);
    return fAccelStepObj != NULL;
}

bool MyIntelGPU::accelStepAttach(uint32_t parentSel) {
    if (!fAccelStepObj) {
        IODebug("accelStepAttach: no step object");
        return false;
    }
    /* parentSel: 0=this, 1=PCI, 2=IOResources (top council option — fully
     * decoupled from display-pipe topology) */
    IOService *parent = NULL;
    if (parentSel == 1)
        parent = fPCIDevice;
    else if (parentSel == 2) {
        IORegistryEntry *re = IORegistryEntry::fromPath("IOResources", gIOServicePlane);
        parent = re ? OSDynamicCast(IOService, re) : NULL;
    } else
        parent = this;
    if (!parent) {
        IOLog("st par fail %u\n", parentSel);
        return false;
    }
    bool ok = fAccelStepObj->attachToParent(parent, gIOServicePlane);
    if (!ok) {
        fAccelStepObj->release();
        fAccelStepObj = NULL;
    }
    return ok;
}

bool MyIntelGPU::accelStepStart(void) {
    if (!fAccelStepObj)
        return false;
    IOService *parent = (fAccelStepMode == kMyIntelAccelAttachUnderPCI) ? (IOService *)fPCIDevice : (IOService *)this;
    /* ⚠️ DANGER STEP: start() publishes nubs + registerService — the stage
     * that froze round-1. Run ONLY when observers are ready for a hang. */
    bool ok = fAccelStepObj->start(parent);
    if (ok) {
        fAccelerator = fAccelStepObj;
        fAccelStepObj = NULL;
    } else {
        IOLog("ss fail");
        fAccelStepObj->detachFromParent(parent, gIOServicePlane);
        fAccelStepObj->release();
        fAccelStepObj = NULL;
    }
    return ok;
}
#endif

/* Hypothesis #11 — BCS engine reset: GDRST domain bit2 (@0x941C) then full
 * legacy-off reprogram + HWS/CSB reinit. This is the exact sequence that
 * un-stuck VDBOX decode originally; engines that were never properly
 * sanitized stay gated forever (queued-never-dispatch signature). */
bool MyIntelGPU::accelBCSReset(void) {
    MyIntelRing *ring = fRingBCS;
    if (!ring || !fRingCallbacks) {
        IOLog("rst no ring\n");
        return false;
    }
    if (!forceWakeGet()) {
        IOLog("rst fw fail\n");
        return false;
    }

    uint32_t base = ring->mmioBase;
    uint32_t esr0 = readReg32(base + RING_ESR_OFFSET);

    bool ok = false;
    writeReg32(0x941Cu, 0x4u); /* GEN11_GRDOM_BLT */
    for (int i = 0; i < 1000; i++) {
        if ((readReg32(0x941Cu) & 0x4u) == 0) {
            ok = true;
            break;
        }
        IODelay(10);
    }

    ring->head = ring->tail;

    if (ok) {
        writeReg32(base + RING_HEAD_REG_OFFSET, 0);
        readReg32(base + RING_HEAD_REG_OFFSET);
        writeReg32(base + RING_TAIL_REG_OFFSET, 0);
        readReg32(base + RING_TAIL_REG_OFFSET);
        writeReg32(base + RING_MODE_GEN7_OFFSET, 0x00080008u);
        readReg32(base + RING_MODE_GEN7_OFFSET);
        writeReg32(base + RING_CONTEXT_STATUS_PTR_OFFSET, CONTEXT_STATUS_PTR_RESET);
        readReg32(base + RING_CONTEXT_STATUS_PTR_OFFSET);
        /* enable_execlists() parity: clear STOP_RING + enable_error_interrupt */
        writeReg32(base + RING_MI_MODE_REG_OFFSET, 0x01000000u);
        readReg32(base + RING_MI_MODE_REG_OFFSET);
        writeReg32(base + RING_EMR_OFFSET, ~0u);
        readReg32(base + RING_EMR_OFFSET);
        writeReg32(base + RING_EIR_OFFSET, ~0u);
        readReg32(base + RING_EIR_OFFSET);
        writeReg32(base + RING_EMR_OFFSET, ~I915_ERROR_INSTRUCTION);
        readReg32(base + RING_EMR_OFFSET);
    }
    if (ok && ring->hwspGgtt) {
        writeReg32(base + RING_HWS_PGA_OFFSET, ring->hwspGgtt);
        readReg32(base + RING_HWS_PGA_OFFSET);
        writeReg32(base + RING_HWS_STAM_OFFSET, ~0U);
        readReg32(base + RING_HWS_STAM_OFFSET);
        if (ring->hwspVaddr) {
            ring->hwspVaddr[HWS_CSB_WRITE_DWORD] = HWS_CSB_ENTRIES_GEN11 - 1;
            memset((uint8_t *)ring->hwspVaddr + HWS_CSB_BUF0_DWORD * 4, 0xFF, HWS_CSB_ENTRIES_GEN11 * sizeof(uint64_t));
        }
    }

    forceWakePut();

    if (ok) {
        ring->head = 0;
        ring->tail = 0;
        ring->space = ring->size - 64;
    }

    IOLog("rst %s %X/%X\n", ok ? "OK" : "TIMEOUT", esr0,
          ok ? readReg32(base + RING_ESR_OFFSET) : esr0);
    return ok;
}

/* BCS engine-reset handshake — i915 parity (gt/intel_reset.c:
 * gen8_engine_reset_prepare / gen8_engine_reset_cancel). The reset is a pair:
 * arm REQUEST_RESET and wait for READY_TO_RESET, run the GDRST domain reset
 * (accelBCSReset), then clear REQUEST_RESET. Forcewake stays held across the
 * window, exactly like the i915 _fw accessors.
 *
 * The 1b084b4 restore additionally wrote "per-engine forcewake" at
 * base+0xA8/0xAC and polled PSMI_CTL bit16 for FW_WAIT. Both are wrong for
 * this silicon and were removed: base+0xA8 is RING_IMR (interrupt mask),
 * base+0xAC is undefined, and RING_PSMI_CTL (base+0x50) only defines bits
 * 0,2,3,4,7,10,12 — there is no FW_WAIT bit and no per-engine forcewake
 * block. Those writes masked BCS interrupts and never woke the engine. */
IOReturn MyIntelGPU::applyEngineResetWARC6Exit(IOPCIDevice *provider) {
    MyIntelRing *ring = fRingBCS;
    if (!ring || !provider) {
        return kIOReturnBadArgument;
    }
    if (!forceWakeGet()) {
        IOLog("wa fw fail\n");
        return kIOReturnTimeout;
    }

    uint32_t base = ring->mmioBase;
    uint32_t ack = readReg32(base + RING_RESET_CTL_OFFSET);
    uint32_t request, mask, want;

    if (ack & RESET_CTL_CAT_ERROR) {
        /* HAS#396813: catastrophic errors bypass the ready sequence and are
         * cleared by HW, so the wait target is "CAT_ERROR dropped". */
        request = RESET_CTL_CAT_ERROR;
        mask = RESET_CTL_CAT_ERROR;
        want = 0;
    } else if (!(ack & RESET_CTL_READY_TO_RESET)) {
        request = RESET_CTL_REQUEST_RESET;
        mask = RESET_CTL_READY_TO_RESET;
        want = RESET_CTL_READY_TO_RESET;
        if (ack & RESET_CTL_REQUEST_RESET) {
            writeReg32(base + RING_RESET_CTL_OFFSET, RESET_CTL_MASKED_DISABLE(RESET_CTL_REQUEST_RESET));
        }
    } else {
        forceWakePut();
        return kIOReturnSuccess;
    }

    writeReg32(base + RING_RESET_CTL_OFFSET, RESET_CTL_MASKED_ENABLE(request));
    bool ready = false;
    for (int i = 0; i < 700; i++) {
        if ((readReg32(base + RING_RESET_CTL_OFFSET) & mask) == want) {
            ready = true;
            break;
        }
        IODelay(1);
    }
    if (!ready) {
        writeReg32(base + RING_RESET_CTL_OFFSET, RESET_CTL_MASKED_DISABLE(request));
        IOLog("wa req=%X ctl=%X\n", request,
              readReg32(base + RING_RESET_CTL_OFFSET));
    }
    forceWakePut();
    return ready ? kIOReturnSuccess : kIOReturnTimeout;
}

/* i915 gen8_engine_reset_cancel(): clear REQUEST_RESET after the GDRST. */
void MyIntelGPU::cancelBCSEngineReset(void) {
    MyIntelRing *ring = fRingBCS;
    if (!ring) {
        return;
    }
    if (!forceWakeGet()) {
        return;
    }
    writeReg32(ring->mmioBase + RING_RESET_CTL_OFFSET, RESET_CTL_MASKED_DISABLE(RESET_CTL_REQUEST_RESET));
    forceWakePut();
}

/* Hypothesis #10 — BCS blit via BATCH+BB_START: the only submission pattern
 * proven on this silicon (gem_test RCS PASS, VDBOX 400fps). Direct-ring BLT
 * placement failed across every class encoding. Batch carries one
 * XY_FAST_COPY_BLT toward the bridge scanout buffer from a source buffer.
 *
 * Ubuntu/Linux i915 pattern (intel_migrate.c emit_copy, i915_gem_client_blt.c):
 *   1. MI_LOAD_REGISTER_IMM(1) -> BLIT_CCTL with MOCS=2 (WB L3+LLC) for src/dst
 *   2. GEN9_XY_FAST_COPY_BLT_10DW with BLT_DEPTH_32 | pitch_bytes
 *   3. Proper 64-bit addressing (upper 32 bits = 0 for 32-bit GGTT)
 *   4. Source/destination are GGTT identity-mapped offsets
 *
 * Windows igdkmdn64.sys pattern (registry reverse-engineered):
 *   - BLIT_CCTL programmed per-engine before blit submission
 *   - MOCS index 2 (WB) for coherent system memory blits
 *   - XY_FAST_COPY_BLT with linear pitch in bytes
 */
bool MyIntelGPU::accelBatchBlit(void) {
    if (!fBridgeBuf) {
        fBridgeBuf = gemBufferCreate(12 * 1024 * 1024, 0, (uint32_t *)fGsm, fGttTotal, (void *)fApertureVA,
                                     fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, this);
        if (!fBridgeBuf) {
            IOLog("bb dst fail\n");
            return false;
        }
    }

    /* Create a source buffer with a known test pattern (solid color) */
    if (!fAccelBatchSrcBuf) {
        fAccelBatchSrcBuf = gemBufferCreate(12 * 1024 * 1024, 0, (uint32_t *)fGsm, fGttTotal, (void *)fApertureVA,
                                            fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, this);
        if (!fAccelBatchSrcBuf) {
            IOLog("bb src fail\n");
            return false;
        }
        /* Fill source with a distinct pattern (0x00FF0000 = red in XRGB) */
        uint32_t *srcPx = (uint32_t *)fAccelBatchSrcBuf->cpuAddr;
        const uint32_t fbBytes = 1920 * 1080 * 4;
        for (uint32_t i = 0; i < fbBytes / 4; i++) {
            srcPx[i] = 0x00FF0000u; /* Red pattern */
        }
        clflushRange(fAccelBatchSrcBuf->cpuAddr, fbBytes);
    }

    if (!fRingBCS || !fRingCallbacks || !fBridgeBuf || !fAccelBatchSrcBuf) {
        IOLog("bb no ring\n");
        return false;
    }

    if (!fAccelBatchBuf) {
        fAccelBatchBuf = gemBufferCreate(0x1000u, 0, (uint32_t *)fGsm, fGttTotal, (void *)fApertureVA, fApertureSize,
                                         &MyIntelGPU::ggttInvalidateTrampoline, this);
        if (!fAccelBatchBuf) {
            IOLog("bb bat fail\n");
            return false;
        }

        /* Build batch buffer following Linux i915 intel_migrate.c emit_copy() pattern:
         *   MI_LOAD_REGISTER_IMM(1) -> BLIT_CCTL (base + 0x204)
         *   GEN9_XY_FAST_COPY_BLT_10DW with BLT_DEPTH_32 | pitch
         *   MI_FLUSH_DW + MI_BATCH_BUFFER_END
         */
        uint32_t *cs = (uint32_t *)fAccelBatchBuf->cpuAddr;
        uint32_t idx = 0;

        /* BLIT_CCTL register offset from BCS engine base (0x22000 + 0x204 = 0x22204) */
        const uint32_t blitCctlReg = BCS0_BASE_REAL + 0x204;
        const uint32_t mocsIndex = 2; /* WB L3+LLC (matches kMocsWb in VCS command) */

        /* MI_LOAD_REGISTER_IMM(1) - 3 dwords */
        cs[idx++] = MI_LOAD_REGISTER_IMM(1);             /* 0x11000001 */
        cs[idx++] = blitCctlReg;                         /* BLIT_CCTL absolute MMIO address */
        cs[idx++] = (mocsIndex << 1) | (mocsIndex << 9); /* SRC_MOCS[6:0] | DST_MOCS[14:8] */

        /* GEN9_XY_FAST_COPY_BLT_10DW - 10 dwords (linear 32bpp, framebuffer-derived stride) */
        const uint32_t hwStride = (fPlaneSnapshotValid && fSavedPlaneStride > 0 && fSavedPlaneStride <= 1024u)
                                      ? (fSavedPlaneStride * 64u)
                                      : (1920u * 4u);
        const uint32_t pitchBytes = hwStride;
        cs[idx++] = GEN9_XY_FAST_COPY_BLT_10DW;    /* 0x50800008 */
        cs[idx++] = BLT_DEPTH_32 | pitchBytes;     /* dst pitch in bytes */
        cs[idx++] = 0;                             /* dst x1,y1 */
        cs[idx++] = (1080u << 16) | 1920u;         /* dst y2,x2 */
        cs[idx++] = fBridgeBuf->ggttOffset;        /* dst GGTT offset (lower 32) */
        cs[idx++] = 0;                             /* dst instance (upper 32 = 0) */
        cs[idx++] = 0;                             /* src x1,y1 */
        cs[idx++] = pitchBytes;                    /* src pitch in bytes */
        cs[idx++] = fAccelBatchSrcBuf->ggttOffset; /* src GGTT offset (lower 32) */
        cs[idx++] = 0;                             /* src instance (upper 32 = 0) */

        /* MI_FLUSH_DW + MI_BATCH_BUFFER_END */
        cs[idx++] = MI_FLUSH_DW;         /* 0x13000001 */
        cs[idx++] = MI_BATCH_BUFFER_END; /* 0x05000000 */

        clflushRange(fAccelBatchBuf->cpuAddr, 0x1000u);
    }

    const uint64_t *bPhys = _gemGetPagesPhys(this, fAccelBatchBuf);
    if (bPhys)
        lrcMapBatchPages(fRingBCS, fAccelBatchBuf->ggttOffset, bPhys, fAccelBatchBuf->size / 4096);

    /* Also map source and destination buffers into PPGTT for the batch */
    const uint64_t *srcPhys = _gemGetPagesPhys(this, fAccelBatchSrcBuf);
    if (srcPhys)
        lrcMapBatchPages(fRingBCS, fAccelBatchSrcBuf->ggttOffset, srcPhys, fAccelBatchSrcBuf->size / 4096);

    const uint64_t *dstPhys = _gemGetPagesPhys(this, fBridgeBuf);
    if (dstPhys)
        lrcMapBatchPages(fRingBCS, fBridgeBuf->ggttOffset, dstPhys, fBridgeBuf->size / 4096);

    /* S5: sanitize ONLY after a hang (the previous submit timed out). Doing a
     * GDRST on every submit threw away work the engine was still running.
     * F3: the reset owns the engine lock (try-lock: skip rather than block). */
    if (fBcsNeedsReset) {
        fBcsNeedsReset = false;
        IOLock *rlk = getEngineLock();
        if (rlk && !IOTryLock(rlk)) {
            IOLog("bb wd busy\n");
            return false;
        }
        bool resetOk = false;
        if (applyEngineResetWARC6Exit(fPCIDevice) == kIOReturnSuccess) {
            resetOk = accelBCSReset();
            cancelBCSEngineReset();
        } else {
            cancelBCSEngineReset();
        }
        if (rlk)
            IOLockUnlock(rlk);
        if (!resetOk) {
            IOLog("bb wd to\n");
            return false;
        }
    }

    /* patchBCS0QueueManagement / applyBLTDummyCtxWA from 1b084b4 are gone on
     * purpose: legacy RING_TAIL is ignored once the ring runs through
     * execlists (so the queue patch was a no-op), and the "dummy" submit
     * pointed BB_START at the real batch — it ran the blit twice and advanced
     * the context head before the oracle sampled it. */

    uint32_t *st = (uint32_t *)((uint8_t *)fRingBCS->lrcVaddr + LRC_STATE_OFFSET);
    uint32_t h0 = st[CTX_RING_HEAD]; /* sample BEFORE any submission */

    /* BB_START into BCS ring + USER_INTERRUPT + submit (VDBOX pattern) */
    if (!ringEmitBatchStart(fRingBCS, fAccelBatchBuf->ggttOffset)) {
        IOLog("bb bbstart fail\n");
        return false;
    }
    ringEmitUserInterrupt(fRingBCS);
    ringSubmit(fRingBCS, fRingCallbacks);

    /* Execution oracle: LRC image head must advance past the pre-submit value */
    for (int i = 0; i < 300; i++) {
        IODelay(100);
        uint32_t h1 = st[CTX_RING_HEAD];
        if (h1 != h0) {
            return true;
        }
    }
    IOLog("bb stuck\n");
    fBcsNeedsReset = true; /* next submit arms the GDRST handshake */
    return false;
}

void MyIntelGPU::armAccelDefer(uint32_t mode) {
    fAccelDeferMode = mode;
    fAccelDeferTimer = IOTimerEventSource::timerEventSource(this, &MyIntelGPU::sAccelDeferTimerFired);
    if (!fAccelDeferTimer || !getWorkLoop() || getWorkLoop()->addEventSource(fAccelDeferTimer) != kIOReturnSuccess) {
        IOLog("ad tmr fail\n");
        if (fAccelDeferTimer) {
            fAccelDeferTimer->release();
            fAccelDeferTimer = NULL;
        }
        return;
    }
    /* t+45s: WindowServer fully composited several seconds of frames on the
     * SW path before the GPU node appears — the whole point of deferral. */
    fAccelDeferTimer->setTimeoutMS(45000);
}

void MyIntelGPU::sAccelDeferTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    MyIntelGPU *self = OSDynamicCast(MyIntelGPU, owner);
    if (!self || self->fStopping) {
        sender->cancelTimeout();
        return;
    }

#if !MYINTEL_THIN_BRIDGE
    if (self->createAcceleratorNode(self->fAccelDeferMode))
    else
        IOLog("ad fail\n");
#else
    (void)self;
    IODebug("[acceldefer] skipped in thin bridge\n");
#endif
}

void MyIntelGPU::sBridgeTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    MyIntelGPU *self = OSDynamicCast(MyIntelGPU, owner);
    if (!self || self->fStopping) {
        sender->cancelTimeout();
        return;
    }

    const uint32_t FB_BYTES = 8294400u;

    /* Lazy-alloc buffer B */
    if (!self->fBridgeBufB) {
        self->fBridgeBufB =
            gemBufferCreate(12 * 1024 * 1024, 0, (uint32_t *)self->fGsm, self->fGttTotal, (void *)self->fApertureVA,
                            self->fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, self);
        if (self->fBridgeBufB) {
            uint32_t *px = (uint32_t *)self->fBridgeBufB->cpuAddr;
            for (uint32_t n = 0; n < FB_BYTES / 4u; n++)
                px[n] = 0x0000FF00u;
            self->clflushRange(self->fBridgeBufB->cpuAddr, FB_BYTES);
        }
    }

    /* ── FIRST TICK: bind A + refresh + evidence dump ── */
    if (self->fBridgeTicks == 0) {
        if (!self->programPlane(self->fBridgeBuf)) {
            IOLog("br bind fail\n");
            sender->setTimeoutMS(1000);
            return;
        }
        memcpy(self->fBridgeBuf->cpuAddr, (const void *)self->fApertureVA, FB_BYTES);
        self->clflushRange(self->fBridgeBuf->cpuAddr, FB_BYTES);
        self->fBridgeShownA = true;


        self->fBridgeTicks++;
        sender->setTimeoutMS(16);
        return;
    }

    MyIntelRing *bcs = self->fRingBCS;

    /* ── CIRCUIT BREAKER latched: pure CPU-copy refresh of shown buffer ── */
    if (self->fBridgeExeclistsOff) {
        MyIntelGEMBuffer *cur = self->fBridgeShownA ? self->fBridgeBuf : self->fBridgeBufB;
        memcpy(cur->cpuAddr, (const void *)self->fApertureVA, FB_BYTES);
        self->clflushRange(cur->cpuAddr, FB_BYTES);
        self->fBridgeTicks++;
        sender->setTimeoutMS(16);
        return;
    }

    /* ── Head sync from CONTEXT IMAGE + stall detection ── */
    uint32_t *st0 = (uint32_t *)((uint8_t *)bcs->lrcVaddr + LRC_STATE_OFFSET);
    uint32_t rawHead = st0[CTX_RING_HEAD] & (bcs->size - 1);
    bool advanced = (rawHead != bcs->head);
    bcs->head = rawHead;
    uint32_t used = (bcs->tail - bcs->head) & (bcs->size - 1);
    if (used > bcs->size - 64)
        used = 24; /* wrapped-empty misread guard */
    bcs->space = (used < bcs->size) ? (bcs->size - used) : 0;

    /* ── DOUBLE-BUFFER: write hidden, flip SURF ── */
    MyIntelGEMBuffer *work = self->fBridgeShownA ? self->fBridgeBufB : self->fBridgeBuf;
    bool fed = false;
    const char *why = "";
    if (self->fRingBCS && ringIsInitialized(bcs)) {
        const uint64_t *wPhys = (const uint64_t *)self->_gemGetPagesPhys(self, work);
        if (wPhys)
            lrcMapBatchPages(bcs, work->ggttOffset, wPhys, work->size / 4096);
        {
            static uint64_t fbPhys[2025];
            static bool fbInit = false;
            if (!fbInit) {
                for (int i = 0; i < 2025; i++)
                    fbPhys[i] = 0x4c800000ULL + (uint64_t)i * 4096;
                fbInit = true;
            }
            lrcMapBatchPages(bcs, 0, fbPhys, 2025);
        }
        const uint32_t brStride = (self->fPlaneSnapshotValid && self->fSavedPlaneStride > 0 && self->fSavedPlaneStride <= 1024u)
                                      ? (self->fSavedPlaneStride * 64u)
                                      : (1920u * 4u);
        if (ringEmitSurfacePresent(bcs, work->ggttOffset, brStride, 0x0, brStride, (uint16_t)(brStride / 4u), 1080)) {
            ringEmitFlushDW(bcs, true, false);
            ringSubmit(bcs, self->fRingCallbacks);
            fed = true;
        } else
            why = "emit-failed";
    }
    if (!fed) {
        memcpy(work->cpuAddr, (const void *)self->fApertureVA, FB_BYTES);
        self->clflushRange(work->cpuAddr, FB_BYTES);
    }

    bool flipped = fed && self->flipPlaneTo(work);
    if (flipped)
        self->fBridgeShownA = !self->fBridgeShownA;
    self->fBridgeTicks++;

    /* Circuit breaker: repeated submits without consumption = engine gated.
     * Latch off execlists -> stable CPU-copy mode for rest of boot. */
    if (fed && !advanced)
        ++self->fBridgeStall;
    else if (advanced)
        self->fBridgeStall = 0;
    if (self->fBridgeStall >= 50 && !self->fBridgeExeclistsOff) {
        self->fBridgeExeclistsOff = true;
    }


    sender->setTimeoutMS(16);
}
void MyIntelGPU::sDelayedDumpTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    MyIntelGPU *me = OSDynamicCast(MyIntelGPU, owner);
    if (me) {
        me->delayedDumpTimerFired(sender);
    }
}

void MyIntelGPU::delayedDumpTimerFired(IOTimerEventSource *sender) {
    fAliveTick++;

    /* 2.0.227: first-IRQ NVRAM marker deferred out of the IRQ path — this
     * ticker runs on the workloop (thread context), safe for registry/NVRAM. */
    if (fFirstIrqSeen && !fFirstIrqMarked) {
        fFirstIrqMarked = true;
        mygpuProgress("irq:first-entry");
    }

    IODebug("ALIVE tick %u (t≈%us, display mode)", fAliveTick, fAliveTick * 5);
    if (fAliveTick <= 6) {
        char tag[32];
        snprintf(tag, sizeof(tag), "alive:%u", fAliveTick);
        mygpuProgress(tag);
    }

    /* 2.0.223: snapshot IRQ + display diagnostics only when debug logging is enabled
     * so normal boots on 2C/4T CPUs do not stall the shared workloop every 5s. */
    if (myIntelDebugLogEnabled()) {
        IOLog("ALIVE %u %llu %llu %llu %llu %u\n",
              fAliveTick, fIrqTotal, fIrqGt0, fIrqGt1, fIrqDisplay, fStormCount);
#if !MYINTEL_THIN_BRIDGE
        if (fFramebuffer) {
            fFramebuffer->dumpDiagnostics();
        }
        if (fDisplayFramebuffer) {
            fDisplayFramebuffer->dumpDiagnostics();
        }
#endif
    }

    if (fAliveTick == 2) {
        IODebug("=== Delayed Display Status (t+10s, display mode) ===");
        dumpDelayedDisplayState();
    }

    /* 2.0.227: retry a kick that was skipped under lock contention — the
     * ALIVE ticker runs on the workloop, so a blocking lock here is safe
     * (the stall that 2.0.225 fixed was the IRQ action, not timers). */
    if (fKickPending) {
        IODebug("ALIVE tick %u: retrying pending kick (fKickPending)", fAliveTick);
        kickCommandSet2();
    }

    processCsbAndFences(0);

    if (fAliveTick >= 60) {
        IODebug("ALIVE ticker done (t≈300s) — system still logging");
        if (sender) {
            sender->cancelTimeout();
            if (fWorkLoop) {
                fWorkLoop->removeEventSource(sender);
            }
            sender->release();
            fDelayedDumpTimer = NULL;
        }
        return;
    }
    if (sender) {
        sender->setTimeoutMS(5000);
    }
}

void MyIntelGPU::armDelayedDisplayDump(void) {
    if (fDelayedDumpTimer)
        return;
    fDelayedDumpTimer = IOTimerEventSource::timerEventSource(this, &MyIntelGPU::sDelayedDumpTimerFired);
    if (!fDelayedDumpTimer) {
        IODebug("Delayed dump: no timer source");
        return;
    }
    IOWorkLoop *wl = getWorkLoop();
    if (!wl || wl->addEventSource(fDelayedDumpTimer) != kIOReturnSuccess) {
        IODebug("Delayed dump: addEventSource failed");
        fDelayedDumpTimer->release();
        fDelayedDumpTimer = NULL;
        return;
    }
    wl->runAction(&MyIntelGPU::sDelayedDumpArmAction, this, NULL, NULL, NULL, NULL);
    IODebug("Delayed display dump armed (IOTimerEventSource, t+10s, alive ticks every 5s)");
}

#pragma mark - Deferred Framebuffer Start (Phase 5d hang fix)

/* Workloop-gated arm — safe to call from start() (non-workloop context).
 * setTimeoutMS: 30000 ms = 30 s (setTimeout() default scale is NANOSECONDS —
 * 10^7 ns = 10 ms, same trap as 2.0.209's delayed dump).
 * Evidence 2026-08-26: t+1s start crashed the machine at Apple-logo stage
 * (display mode A/B test) — IOFramebuffer registration collided with
 * IONDRVFramebuffer console ownership before logging came alive.
 * t+30s lets WindowServer/desktop settle so any failure is observable. */
IOReturn MyIntelGPU::sFramebufferStartArmAction(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3) {
    MyIntelGPU *me = OSDynamicCast(MyIntelGPU, owner);
    if (me && me->fFramebufferStartTimer) {
        uint32_t delayMs = 30000; /* proven-safe default (see comment above) */
        uint32_t arg = 0;
        uint32_t fbArg = 0;
        const bool fbOn = (PE_parse_boot_argn("myigpu_fb", &fbArg, sizeof(fbArg)) && fbArg != 0) ||
                          (PE_parse_boot_argn("myintelfb", &fbArg, sizeof(fbArg)) && fbArg != 0);
        if (PE_parse_boot_argn("myigpu_fbdelay", &arg, sizeof(arg))) {
            /* Explicit value always wins, including 0 (timer on the workloop
             * still fires after registerService returns, so this is not the
             * synchronous-in-start() hang of 2.0.212; 0 is for testing whether
             * registering before WindowServer builds its presentment map makes
             * our FB the main display). */
            delayMs = arg;
        } else if (fbOn) {
            /* Owner spec (2026-12-15): with myigpu_fb=1 the framebuffer must
             * claim the display before .Display_boot settles, so the 30 s wait
             * is cut to 3 s. If this boot hangs at Apple-logo, boot with
             * myigpu_fbdelay=30000 (or drop myigpu_fb) to recover. */
            delayMs = 3000;
        }
        me->fFramebufferStartTimer->setTimeoutMS(delayMs);
        IODebug("Deferred FB start armed at t+%u ms", delayMs);
    }
    return kIOReturnSuccess;
}

void MyIntelGPU::sFramebufferStartTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    MyIntelGPU *me = OSDynamicCast(MyIntelGPU, owner);
    if (me) {
        me->framebufferStartTimerFired(sender);
    }
}

void MyIntelGPU::framebufferStartTimerFired(IOTimerEventSource *sender) {
#if MYINTEL_THIN_BRIDGE
    (void)sender;
#else
    if (sender) {
        sender->cancelTimeout();
        if (fWorkLoop) {
            fWorkLoop->removeEventSource(sender);
        }
        sender->release();
        fFramebufferStartTimer = NULL;
    }

    if (!fDisplayFramebuffer) {
        IODebug("Deferred FB start: no framebuffer to start");
        return;
    }

    mygpuProgress("defer:fire");
    IODebug("Deferred FB start: MyIntelFramebuffer::start() (t+30s, workloop ctx)");
    if (!fDisplayFramebuffer->start(this)) {
        IODebug("  ERROR: MyIntelFramebuffer::start() failed (deferred)");
        mygpuProgress("defer:mfb-FAIL");
        fDisplayFramebuffer->detachFromParent(fPCIDevice, gIOServicePlane);
        fDisplayFramebuffer->release();
        fDisplayFramebuffer = NULL;
        return;
    }
    mygpuProgress("defer:mfb-done");
    IODebug("  MyIntelFramebuffer started successfully (deferred)");
    IODebug("  Starting interrupts (Phase 3 wiring)...");
    safeInitInterrupts();
    armVblankTicker(); /* ป้อนสัญญาณ VSync 60Hz ให้ MyIntelFramebuffer แก้อาการ synchronize timed out */
    mygpuProgress("defer:irq-done");
#endif
}

void MyIntelGPU::armDeferredFramebufferStart(void) {
    if (fFramebufferStartTimer)
        return;
    fFramebufferStartTimer = IOTimerEventSource::timerEventSource(this, &MyIntelGPU::sFramebufferStartTimerFired);
    if (!fFramebufferStartTimer) {
        IODebug("Deferred FB start: no timer source");
        return;
    }
    IOWorkLoop *wl = getWorkLoop();
    if (!wl || wl->addEventSource(fFramebufferStartTimer) != kIOReturnSuccess) {
        IODebug("Deferred FB start: addEventSource failed");
        fFramebufferStartTimer->release();
        fFramebufferStartTimer = NULL;
        return;
    }
    wl->runAction(&MyIntelGPU::sFramebufferStartArmAction, this, NULL, NULL, NULL, NULL);
    IODebug("Deferred framebuffer start armed (IOTimerEventSource, t+30s after Phase 7)");
}

#pragma mark - Step A: Synthetic Vblank Ticker (60Hz)

/* Step A (user-approved 2026-09-09): the HW display interrupt armed by
 * safeInitInterrupts()/enableVblankInterrupt() never asserts on this Gen12
 * RPL path (frame counter stays 0), so feed MyIntelFramebuffer::handleVblank()
 * from the workloop at ~60Hz via notifyVblank(). Gives WindowServer a live
 * frame counter without touching any display registers. */
void MyIntelGPU::sVblankTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    MyIntelGPU *me = OSDynamicCast(MyIntelGPU, owner);
    if (me) {
        me->vblankTimerFired(sender);
    }
}

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::probeGuCAndBootFB()
 *
 *  WTLIntelGfx blueprint phases A1 + A6 (READ-ONLY).
 *
 *  A1: report GuC/WOPCM status registers (never programmed here).
 *  A6: locate the firmware boot framebuffer from the enabled plane
 *      registers, resolve its GGTT range through the GGTT table at
 *      BAR0 + 8 MiB (i915 GSM_OFFSET = 0x800000), then check whether
 *      that range collides with the GuC reserved top (GUC_GGTT_TOP =
 *      0xFEE00000, i915 reserves [0xFEE00000, 4 GiB) for uC images) or
 *      with the GGTT ranges our own GEM ring buffers occupy.
 *
 *  This function NEVER writes a display register or a GGTT entry. All
 *  results are published with setProperty() on this node so they can be
 *  read back with `ioreg -rc MyIntelGPU -d 1` even when `log show`
 *  hides kernel IOLog output on macOS 26.
 * ─────────────────────────────────────────────────────────────────
 */
/* A6 per-plane detail: 0 = summary keys only (default; keeps the binary small),
 * 1 = one key set per enabled plane (BootFB*_A/_B/_C/_D). */
#ifndef MYINTEL_A6_DETAIL
#define MYINTEL_A6_DETAIL 0
#endif

void MyIntelGPU::probeGuCAndBootFB(void) {
    if (!fRegs || !isValidRegs())
        return;

    /* ── A1: GuC / WOPCM status (read-only, never programmed here) ── */
    const uint32_t gucStatus = readReg32(GUC_STATUS_REG);
    const uint32_t wopcmSizeReg = readReg32(GUC_WOPCM_SIZE_REG);
    const uint32_t wopcmOffReg = readReg32(DMA_GUC_WOPCM_OFFSET_REG);
    const uint32_t ukernel = (gucStatus & GS_UKERNEL_MASK) >> GS_UKERNEL_SHIFT;
    const bool gucReady = (ukernel == GUC_LOAD_STATUS_READY);
    const bool wopcmLocked = (wopcmSizeReg & GUC_WOPCM_SIZE_LOCKED) != 0;
    const bool wopcmValid = (wopcmOffReg & GUC_WOPCM_OFFSET_VALID) != 0;

    setProperty("GuCStatusReg", (uint64_t)gucStatus, 32);
    setProperty("GuCReady", gucReady);
    setProperty("GuCWopcmSizeReg", (uint64_t)wopcmSizeReg, 32);
    setProperty("GuCWopcmLocked", wopcmLocked);
    setProperty("GuCWopcmOffsetReg", (uint64_t)wopcmOffReg, 32);
    setProperty("GuCWopcmOffsetValid", wopcmValid);

    /* ── A6: boot firmware framebuffer vs GuC top / our GEM ranges ──
     * READ-ONLY: no display register and no GGTT entry is written. The GGTT
     * PTE array is the table mapped at BAR0 + 8 MiB (i915 GSM_OFFSET); fGsm
     * is that same mapping once Phase 6 ran, so prefer it and fall back to
     * raw MMIO reads. */
    const uint32_t gsmBar0Offset = 0x800000u; /* i915 GSM_OFFSET (GGTT table in BAR0) */
    const uint64_t gucGgttTop = 0xFEE00000ULL; /* i915 GUC_GGTT_TOP */
    const uint64_t gucGgttEnd = 1ULL << 32;    /* GuC address space ends at 4 GiB */

    auto readGgttPte = [&](uint32_t pg) -> uint64_t {
        if (fGsm) {
            volatile uint64_t *gsm64 = (volatile uint64_t *)fGsm;
            return gsm64[pg];
        }
        const uint32_t lo = readReg32(gsmBar0Offset + pg * 8u);
        const uint32_t hi = readReg32(gsmBar0Offset + pg * 8u + 4u);
        return ((uint64_t)hi << 32) | (uint64_t)lo;
    };

    /* Every GEM buffer this kext owns: GGTT range + physical pages. */
    MyIntelGEMBuffer *gems[32];
    uint32_t gemCount = 0;
    auto addGem = [&](MyIntelGEMBuffer *g) {
        if (g && gemCount < 32)
            gems[gemCount++] = g;
    };
    addGem(fGemRingRCS);
    addGem(fGemRingBCS);
    addGem(fGemRingVCS);
    addGem(fGemRingVCS2);
    addGem(fGemRingVECS);
    addGem(fCtbBlob);
    addGem(fGucAdsBlob);
    addGem(fPlaneTestBuf);
    addGem(fFlipBufs[0]);
    addGem(fFlipBufs[1]);
    addGem(fBridgeBuf);
    addGem(fBridgeBufB);
    addGem(fAccelBatchBuf);
    addGem(fAccelBatchSrcBuf);
    addGem(fBcsFenceBuf);
    addGem(fRcsFenceBuf);
    addGem(fMilestoneBSurface);
    addGem(fMilestoneBCopy);
    addGem(fMilestoneBBatch);
    for (uint32_t i = 0; i < kMyIntelBcsPoolSize; i++)
        addGem(fBcsBatchPool[i]);

    /* Pipe D primary plane (SKL+ layout: PIPE_D_BASE 0x73000 + 0x100). */
    const uint32_t planeBase[4] = {PLANE_A_BASE, PLANE_B_BASE, PLANE_C_BASE, 0x73100};
    uint32_t enabledPlanes = 0;

    for (int p = 0; p < 4; p++) {
        const uint32_t base = planeBase[p];
        const uint32_t ctl = readReg32(base + PLANE_CTL_OFFSET);
        if ((ctl & PLANE_CTL_ENABLE) == 0)
            continue;
        enabledPlanes++;

        const uint32_t surf = readReg32(base + PLANE_SURF_OFFSET);
        const uint32_t strideReg = readReg32(base + PLANE_STRIDE_OFFSET) & 0x3FFu; /* 10-bit, 64B units */
        const uint32_t sizeReg = readReg32(base + PLANE_SIZE_OFFSET);
        const uint32_t height = ((sizeReg >> 16) & 0xFFFFu) + 1u;
        const uint64_t fbBytes = (uint64_t)(strideReg * 64u) * (uint64_t)height;

        const uint64_t ggttStart = (uint64_t)surf & ~0xFFFULL;
        const uint64_t ggttEnd = ggttStart + ((fbBytes + 0xFFFULL) & ~0xFFFULL);
        const uint32_t firstPage = (uint32_t)(ggttStart >> 12);
        uint32_t pageCount = (uint32_t)((fbBytes + 0xFFFULL) >> 12);
        if (pageCount == 0)
            pageCount = 1;
        /* Bound the walk before touching PTEs: never read past the GGTT
         * (this also stops firstPage+i from wrapping uint32 on a malformed
         * SURF) and cap the diagnostic span at 256 MiB (65536 pages). */
        uint32_t walkPages = pageCount;
        if (firstPage >= fGttTotal) {
            walkPages = 0;
        } else {
            const uint32_t maxPages = fGttTotal - firstPage;
            if (walkPages > maxPages)
                walkPages = maxPages;
            if (walkPages > 65536u)
                walkPages = 65536u;
        }

        /* Walk the WHOLE PTE run: real physical span + holes. */
        uint64_t physMin = ~0ULL;
        uint64_t physMax = 0;
        uint32_t present = 0;
        uint32_t missing = 0;
        for (uint32_t i = 0; i < walkPages; i++) {
            const uint32_t pg = firstPage + i;
            if (pg >= fGttTotal) {
                missing++;
                continue;
            }
            const uint64_t pte = readGgttPte(pg);
            if ((pte & 1u) == 0) {
                missing++;
                continue;
            }
            const uint64_t phys = pte & GEM_PTE_ADDR_MASK;
            present++;
            if (phys < physMin)
                physMin = phys;
            if (phys + GEM_PAGE_SIZE > physMax)
                physMax = phys + GEM_PAGE_SIZE;
        }
        missing += pageCount - walkPages; /* pages beyond GGTT / diagnostic cap */
        if (present == 0)
            physMin = 0;

        const bool overlapGuc = ggttStart < gucGgttEnd && ggttEnd > gucGgttTop;
        bool overlapGem = false;
        for (uint32_t i = 0; i < gemCount; i++) {
            MyIntelGEMBuffer *g = gems[i];
            const uint64_t gStart = g->ggttOffset;
            const uint64_t gEnd = gStart + g->size;
            if (ggttStart < gEnd && ggttEnd > gStart) {
                overlapGem = true;
                continue;
            }
            if (present && g->pagesPhys) {
                for (uint32_t k = 0; k < g->pages; k++) {
                    const uint64_t pa = g->pagesPhys[k];
                    if (pa >= physMin && pa < physMax) {
                        overlapGem = true;
                        break;
                    }
                }
            }
        }

        /* First enabled plane fills the contract summary keys. */
        if (enabledPlanes == 1) {
            setProperty("BootFBPlaneSurf", ggttStart, 64);
            setProperty("BootFBSize", ggttEnd - ggttStart, 64);
            setProperty("BootFBPhysical", physMin, 64);
            setProperty("BootFBOverlapGuC", overlapGuc);
            setProperty("BootFBOverlapGEM", overlapGem);
            setProperty("BootFBMissingPages", (uint64_t)missing, 32);
        }

#if MYINTEL_A6_DETAIL
        {
            char key[48];
            snprintf(key, sizeof(key), "BootFBPlaneSurf_%d", p);
            setProperty(key, ggttStart, 64);
            snprintf(key, sizeof(key), "BootFBSize_%d", p);
            setProperty(key, ggttEnd - ggttStart, 64);
            snprintf(key, sizeof(key), "BootFBPhysStart_%d", p);
            setProperty(key, physMin, 64);
            snprintf(key, sizeof(key), "BootFBPhysEnd_%d", p);
            setProperty(key, physMax, 64);
            snprintf(key, sizeof(key), "BootFBPagesPresent_%d", p);
            setProperty(key, (uint64_t)present, 32);
            snprintf(key, sizeof(key), "BootFBMissingPages_%d", p);
            setProperty(key, (uint64_t)missing, 32);
            snprintf(key, sizeof(key), "BootFBOverlapGuC_%d", p);
            setProperty(key, overlapGuc);
            snprintf(key, sizeof(key), "BootFBOverlapGEM_%d", p);
            setProperty(key, overlapGem);
            IOLog("A6 p%d c=%X %u/%u w=%u\n", p, ctl, firstPage, pageCount, walkPages);
        }
#endif
    }

    setProperty("BootFBEnabledPlanes", (uint64_t)enabledPlanes, 32);
    if (enabledPlanes == 0) {
        setProperty("BootFBPlaneSurf", (uint64_t)0, 64);
        setProperty("BootFBSize", (uint64_t)0, 64);
        setProperty("BootFBOverlapGuC", false);
        setProperty("BootFBOverlapGEM", false);
    }
}

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::probeFirmwareDisplay()
 *
 *  Phase B step 1 (READ-ONLY): report the display state the firmware
 *  already programmed on Pipe A, so later work can reuse it instead of
 *  programming modes itself.
 *
 *  HARD RULE: this function NEVER writes PIPECONF / TRANSCONF / DPLL /
 *  PLANE_CTL / PLANE_SURF (a wrong write there blacks the panel). Only
 *  readReg32() and setProperty()/IOLog() are used.
 *
 *  Gate: boot-arg myfwprobe=1 (default OFF). myigpu_fb is deliberately
 *  NOT the gate: it also enables initDisplay() register writes.
 * ─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::probeFirmwareDisplay(void) {
    int arg = 0;
    /* Default ON — myfwprobe=0 disables. */
    if (PE_parse_boot_argn("myfwprobe", &arg, sizeof(arg)) && arg == 0) {
        setProperty("FwDisplayProbe", "off (myfwprobe=0)");
        return;
    }

    /* ── B2 (5.0.442): NVRAM 2-strike boot-black guard ──────────────────────
     * Zero-modeset takeover could black the panel if the display registers
     * are inconsistent.  We track how many times this probe ran across boots
     * in NVRAM key "myintel-zfb-strikes".  If the count reaches 2 we disable
     * the probe automatically and log the reason.
     *
     * Strike logic:
     *   • On entry: increment strike counter in NVRAM.
     *   • On clean exit (after all setProperty calls): reset counter to 0.
     *   A boot that panics or wedges before the clean-exit reset leaves the
     *   counter incremented, so the second failure silences the probe.
     *
     * Rollback: add boot-arg myfwprobe=0 (gate above) or delete the NVRAM
     * key with  `nvram -d myintel-zfb-strikes` from Terminal / Recovery.
     * ────────────────────────────────────────────────────────────────────── */
    {
        static const char kStrikeKey[] = "myintel-zfb-strikes";
        static const uint32_t kStrikeMax = 2;
        IORegistryEntry *nvram = IORegistryEntry::fromPath("IODTNVRAM", gIOServicePlane);
        if (nvram) {
            uint32_t strikes = 0;
            OSObject *obj = nvram->copyProperty(kStrikeKey);
            OSData   *dat = OSDynamicCast(OSData, obj);
            if (dat && dat->getLength() == sizeof(uint32_t))
                memcpy(&strikes, dat->getBytesNoCopy(), sizeof strikes);
            OSSafeReleaseNULL(obj);

            if (strikes >= kStrikeMax) {
                IOLog("B2 %u>=%u off\n", strikes, kStrikeMax);
                setProperty("FwDisplayProbe", "suppressed (zfb-strikes limit)");
                setProperty("FwZfbStrikes",   (uint64_t)strikes, 32);
                nvram->release();
                return;
            }

            /* Increment before probing — a wedge leaves the counter up */
            uint32_t newStrikes = strikes + 1;
            OSData *nd = OSData::withBytes(&newStrikes, sizeof newStrikes);
            if (nd) { nvram->setProperty(kStrikeKey, nd); nd->release(); }
            setProperty("FwZfbStrikes", (uint64_t)newStrikes, 32);
            nvram->release();
        }
    }
    if (!fRegs || !isValidRegs()) {
        setProperty("FwDisplayProbe", "no MMIO");
        return;
    }

    /* Read-only snapshot of what the firmware left enabled.
     * S7: the enable bit 31 lives in PIPECONF_A (0x70008), NOT at 0x60008.
     * 0x60008 is TRANS_HSYNC_A (a timing register) — reading it as
     * "TRANS_CONF" made FwTransEnabled meaningless. */
    const uint32_t pipeConf = readReg32(PIPE_A_BASE + 0x08);          /* PIPE_CONF_A   */
    const uint32_t transConf = readReg32(PIPE_A_BASE + 0x08);         /* PIPE_CONF_A (0x70008) = pipe/transcoder enable */
    const uint32_t htotal = readReg32(TRANSCODER_A_BASE + 0x00);       /* HTOTAL_A      */
    const uint32_t vtotal = readReg32(TRANSCODER_A_BASE + 0x0C);       /* VTOTAL_A      */
    /* Sync edges for AGDC IOFBTimingWords: TRANS_HSYNC_A = 0x60008,
     * TRANS_VSYNC_A = 0x60014; fields are [13:0] start-1 / [29:16] end-1. */
    const uint32_t hSync = readReg32(TRANSCODER_A_BASE + 0x08);
    const uint32_t vSync = readReg32(TRANSCODER_A_BASE + 0x14);
    const uint32_t planeCtl = readReg32(PLANE_A_BASE + PLANE_CTL_OFFSET);
    const uint32_t planeStrideReg = readReg32(PLANE_A_BASE + PLANE_STRIDE_OFFSET) & 0x3FFu;
    const uint32_t planeSize = readReg32(PLANE_A_BASE + PLANE_SIZE_OFFSET);
    const uint32_t planeSurf = readReg32(PLANE_A_BASE + PLANE_SURF_OFFSET) & ~0xFFFu;
    const uint32_t fr0 = readReg32(PIPE_A_BASE + 0x40); /* PIPE_FRMCOUNT_G4X (0x70040) */
    IOSleep(20);                                      /* 20 ms > 16.67 ms/frame @60Hz — catches >= 1 VBlank */
    const uint32_t fr1 = readReg32(PIPE_A_BASE + 0x40);

    const uint32_t hActive = (htotal & 0xFFFFu) + 1u;
    const uint32_t hTotal = (htotal >> 16) + 1u;
    const uint32_t vActive = (vtotal & 0xFFFFu) + 1u;
    const uint32_t vTotal = (vtotal >> 16) + 1u;
    /* 5.0.447: publish AGDC timing words here, not in MyIntelFramebuffer.
     * In THIN_BRIDGE mode the real framebuffer under GFX0 is Apple's
     * .Display_boot (IONDRVFramebuffer), so MyIntelFramebuffer::start() and
     * its publishIORegistryProperties() may never run.  probeFirmwareDisplay()
     * runs at ~95 ms, well before MyIntelAGDC's 500 ms scan, so GFX0 and this
     * node both carry the words by the time AGDC asks for them.
     * Sanity: Active <= SyncStart < SyncEnd <= Total; otherwise fall back to
     * the known 1920x1080 eDP edges (1968/2000/1083/1088). */
    {
        uint32_t hss = (hSync & 0x3FFFu) + 1u, hse = ((hSync >> 16) & 0x3FFFu) + 1u;
        uint32_t vss = (vSync & 0x3FFFu) + 1u, vse = ((vSync >> 16) & 0x3FFFu) + 1u;
        if (!(hActive <= hss && hss < hse && hse <= hTotal &&
              vActive <= vss && vss < vse && vse <= vTotal)) {
            hss = 1968u; hse = 2000u; vss = 1083u; vse = 1088u;
        }
        const uint32_t tw[13] = {0x4b350001u, 138660000u, hActive, hss, hse, hTotal,
                                 vActive,     vss,        vse,    vTotal, 60000u, 1u, 1u};
        OSData *twData = OSData::withBytes(tw, sizeof tw);
        if (twData) {
            setProperty("IOFBTimingWords", twData);
            if (fPCIDevice)
                fPCIDevice->setProperty("IOFBTimingWords", twData);
            twData->release();
        }
    }
    const uint32_t height = ((planeSize >> 16) & 0xFFFFu) + 1u;
    const uint32_t strideBytes = planeStrideReg * 64u;
    const uint32_t fbBytes = strideBytes * height;

    /* FwSurfPhys: resolve the GGTT page-table entry for the boot framebuffer.
     * planeSurf is a GGTT byte address (GTT offset from PLANE_SURF); shift right 12 to get the PTE index.
     * We read from fGsm if available (identical to BAR0+8MiB), otherwise fall back to raw BAR0 reads.
     * Crucially we do NOT guard on fGttTotal here — fGttTotal may be 0 if the GGTT allocator has not
     * run yet, but the firmware PTE at probeGuCAndBootFB()-confirmed address 0x4C800000 is always valid. */
    uint64_t phys = 0;
    if (planeSurf) {
        const uint32_t pg = planeSurf >> 12;
        uint64_t pte = 0;
        if (fGsm) {
            pte = ((volatile uint64_t *)fGsm)[pg];
        } else {
            /* BAR0 + 8 MiB (GSM_OFFSET) is the GGTT table: same as probeGuCAndBootFB() */
            pte = ((uint64_t)readReg32(0x800000u + pg * 8u + 4u) << 32) |
                  readReg32(0x800000u + pg * 8u);
        }
        if (pte & 1u)                       /* bit 0 = PTE valid */
            phys = pte & GEM_PTE_ADDR_MASK; /* bits 45:12 = physical page address */
    }

    const bool pipeOn = (pipeConf & 0x80000000u) != 0;
    const bool transOn = (transConf & 0x80000000u) != 0;
    const bool planeOn = (planeCtl & PLANE_CTL_ENABLE) != 0;

    setProperty("FwDisplayProbe", "on (read-only)");
    setProperty("FwPipeEnabled", pipeOn);
    setProperty("FwTransEnabled", transOn);
    setProperty("FwPlaneEnabled", planeOn);
    setProperty("FwHActive", (uint64_t)hActive, 32);
    setProperty("FwVActive", (uint64_t)vActive, 32);
    setProperty("FwHTotal", (uint64_t)hTotal, 32);
    setProperty("FwVTotal", (uint64_t)vTotal, 32);
    setProperty("FwStrideBytes", (uint64_t)strideBytes, 32);
    setProperty("FwFBBytes", (uint64_t)fbBytes, 32);
    setProperty("FwSurfGgtt", (uint64_t)planeSurf, 64);
    setProperty("FwSurfPhys", phys, 64);
    setProperty("FwFrames2ms", (uint64_t)(fr1 - fr0), 32);

    /* B2 (5.0.442): probe completed cleanly — reset NVRAM strike counter to 0
     * so a future boot does not mistakenly suppress the probe. */
    {
        static const char kStrikeKey[] = "myintel-zfb-strikes";
        IORegistryEntry *nvram = IORegistryEntry::fromPath("IODTNVRAM", gIOServicePlane);
        if (nvram) {
            uint32_t zero = 0;
            OSData *nd = OSData::withBytes(&zero, sizeof zero);
            if (nd) { nvram->setProperty(kStrikeKey, nd); nd->release(); }
            nvram->release();
        }
        setProperty("FwZfbStrikes", (uint64_t)0, 32);
    }
}

void MyIntelGPU::vblankTimerFired(IOTimerEventSource *sender) {
    /* 5.0.428: was a no-op (never rescheduled) under MYINTEL_THIN_BRIDGE, so an
     * armed ticker fired once and WS waited on a framebuffer that never vsyncs.
     * Tick in both builds; notifyVblank() itself null-checks the FB pointer. */
    if (fStopping) {
        sender->cancelTimeout();
        return;
    }
    notifyVblank();
    fVblankTick++;
    if (myIntelDebugLogEnabled() && (fVblankTick % 300) == 1) { /* ~every 5s - debug only */
#if !MYINTEL_THIN_BRIDGE
        IOLog("vb %u %llu\n", fVblankTick,
              fDisplayFramebuffer ? fDisplayFramebuffer->getFrameCounter() : 0);
#else
#endif
    }
    /* Alternate 16/17ms (~60.6Hz avg) instead of fixed 16ms = 62.5Hz, which
     * beats against the 60Hz mode getVBLTime() reports (16666667ns). */
    sender->setTimeoutMS((fVblankTick & 1U) ? 17 : 16);
}

void MyIntelGPU::armVblankTicker(void) {
#if MYINTEL_THIN_BRIDGE
    /* THIN_BRIDGE: no display-FB consumer exists (notifyVblank is a no-op) —
     * never arm the synthetic 60Hz ticker in middleman mode. */
    return;
#endif
    if (fVblankTimer)
        return;
    fVblankTimer = IOTimerEventSource::timerEventSource(this, &MyIntelGPU::sVblankTimerFired);
    if (!fVblankTimer) {
        IODebug("Vblank ticker: no timer source");
        return;
    }
    IOWorkLoop *wl = getWorkLoop();
    if (!wl || wl->addEventSource(fVblankTimer) != kIOReturnSuccess) {
        IODebug("Vblank ticker: addEventSource failed");
        fVblankTimer->release();
        fVblankTimer = NULL;
        return;
    }
    fVblankTimer->setTimeoutMS(16);
    IODebug("Vblank ticker armed (synthetic 60Hz)");
}

bool MyIntelGPU::programPlane(MyIntelGEMBuffer *buf, bool fillTestPattern, uint32_t hActive, uint32_t vActive) {
#if MYINTEL_THIN_BRIDGE
    (void)buf;
    (void)fillTestPattern;
    (void)hActive;
    (void)vActive;
    return false;
#else
    if (!buf || !fRegs || !isValidRegs())
        return false;
    if (buf->magic != GEM_BUFFER_MAGIC || !buf->ggttOffset || !buf->cpuAddr)
        return false;

    /* NV12: Y plane (hActive B/row) then interleaved UV at uvOffset.
     * XRGB: one 32-bit plane. */
    const uint32_t stride = fPlaneNV12 ? hActive : hActive * 4;
    const uint32_t uvOffset = fPlaneNV12 ? ((hActive * vActive + 4095u) & ~4095u) : 0;
    const uint32_t fbBytes = fPlaneNV12 ? uvOffset + stride * (vActive / 2) : stride * vActive;
    if (buf->size < fbBytes)
        return false;

    if (fillTestPattern) {
        if (fPlaneNV12) {
            /* Two flat luma halves (top=16, bottom=235): a stride/tiling error
             * shows as a misplaced boundary line; neutral chroma (U=V=128) so a
             * wrong AUX_DIST shows as a luma anomaly against the expected gray. */
            uint8_t *base = (uint8_t *)buf->cpuAddr;
            const uint32_t half = (uint32_t)((uint64_t)vActive * stride / 2);
            memset(base, 16, half);
            memset(base + half, 235, half);
            memset(base + uvOffset, 0x80, stride * (vActive / 2));
        } else {
            uint32_t *px = (uint32_t *)buf->cpuAddr;
            for (uint32_t i = 0; i < fbBytes / 4; i++)
                px[i] = 0x000000FF; /* solid blue */
        }
        clflushRange(buf->cpuAddr, fbBytes);
    }

    const uint32_t planeBase = PLANE_A_BASE;

    /* Snapshot the previous plane state so restorePlane() can put the
     * scanout back when this buffer is destroyed (a client exiting must not
     * leave the plane pointing at freed GGTT — that blacks out the panel). */
    buf->planeSavedCtl = readReg32(planeBase + PLANE_CTL_OFFSET);
    buf->planeSavedStride = readReg32(planeBase + PLANE_STRIDE_OFFSET);
    buf->planeSavedSize = readReg32(planeBase + PLANE_SIZE_OFFSET);
    buf->planeSavedSurf = readReg32(planeBase + PLANE_SURF_OFFSET);

    uint32_t ctl = buf->planeSavedCtl;

    if (fPlaneNV12) {
        /* NV12 state lives in PLANE_COLOR_CTL (Gen12 moved YUV CSC out of
         * PLANE_CTL) + the four plane-offset registers; both dormant for XRGB. */
        buf->planeSavedColorCtl = readReg32(planeBase + PLANE_COLOR_CTL_OFFSET);
        buf->planeSavedOffset = readReg32(planeBase + PLANE_OFFSET_OFFSET);
        buf->planeSavedAuxDist = readReg32(planeBase + PLANE_AUX_DIST_OFFSET);
        buf->planeSavedAuxOffset = readReg32(planeBase + PLANE_AUX_OFFSET_OFFSET);
        buf->planeIsNV12 = true;

        uint32_t colorCtl = buf->planeSavedColorCtl & ~PLANE_COLOR_CSC_MODE_MASK;
        colorCtl |= PLANE_COLOR_CSC_MODE_YUV709_TO_RGB709 | PLANE_COLOR_PLANE_GAMMA_DISABLE |
                    PLANE_COLOR_YUV_RANGE_CORRECTION_DISABLE;
        writeReg32(planeBase + PLANE_COLOR_CTL_OFFSET, colorCtl);
        writeReg32(planeBase + PLANE_OFFSET_OFFSET, 0);
        writeReg32(planeBase + PLANE_AUX_OFFSET_OFFSET, 0);
        writeReg32(planeBase + PLANE_AUX_DIST_OFFSET, uvOffset);

        /* Clear the XRGB format/modifier selectors, then set NV12 (linear). */
        ctl &= ~(PLANE_CTL_FORMAT_MASK | PLANE_CTL_TILED_MASK);
        ctl |= PLANE_CTL_FORMAT_NV12;
    } else {
        ctl |= PLANE_CTL_ENABLE;
        writeReg32(planeBase + PLANE_CTL_OFFSET, ctl);
    }

    /* PLANE_STRIDE is a 12-bit field in 64-byte units (i915 skl_program_plane:
     * intel_de_write(PLANE_STRIDE, stride / 64)). Writing raw bytes (7680)
     * truncates to 0x0E00 (3584) = 229,376 B/row, running scanout off the end
     * of the framebuffer -> "top striped, bottom black" + latched plane fault. */
    writeReg32(planeBase + PLANE_STRIDE_OFFSET, stride / 64);
    writeReg32(planeBase + PLANE_SIZE_OFFSET, ((vActive - 1) << 16) | (hActive - 1));
    writeReg32(planeBase + PLANE_SURF_OFFSET, buf->ggttOffset);
    if (fPlaneNV12) {
        /* i915 programs PLANE_CTL last (skl_program_plane): enable only once
         * geometry + color registers are in place. */
        writeReg32(planeBase + PLANE_CTL_OFFSET, ctl | PLANE_CTL_ENABLE);
    }

    uint32_t live = 0;
    bool latched = false;
    int loops_run = 0;

    for (int i = 0; i < 340; i++) {
        /* Read hardware state immediately on the first pass */
        live = readReg32(planeBase + PLANE_SURFLIVE_OFFSET);

        /* Mask the lower 4KB page offset to match the base GGTT boundary */
        if ((live & ~0xFFFU) == (buf->ggttOffset & ~0xFFFU)) {
            latched = true;
            loops_run = i;
            break;
        }

        /* Micro-delay window to allow hardware display engine to commit the plane */
        IODelay(50);
    }

    if (latched) {
        /* Success Path: Hardware fully committed the surface allocation */
        IODebug("[programPlane] flip LATCHED ggtt=%X loops=%d", buf->ggttOffset, loops_run);
    } else {
        /* Safety Path: Fallback graceful commit log as per driver original design */
        IODebug("[programPlane] flip NOT-latched (live=%X)", live);
    }

    /* We wrote the plane registers, so we MUST restore them when the buffer
     * is destroyed — regardless of whether SURFLIVE latched within our poll
     * window (latched can be 0 here yet still commit a frame later; leaving
     * planeBound=false would let the plane scan freed GGTT = black panel). */
    buf->planeBound = true;
    buf->state |= GEM_STATE_SCANOUT; /* unbind/destroy must refuse while set */
    IOLog("PL %u pres %p %X\n", buf->bindSeq, buf, buf->ggttOffset);
    return latched;
#endif
}

void MyIntelGPU::restorePlane(MyIntelGEMBuffer *buf) {
#if MYINTEL_THIN_BRIDGE
    (void)buf;
#else
    if (!buf || buf->magic != GEM_BUFFER_MAGIC || !buf->planeBound)
        return;
    if (!fRegs || !isValidRegs())
        return;

    IOLog("PL %u ret %p %X %X\n", buf->bindSeq, buf, buf->ggttOffset, buf->planeSavedSurf);
    const uint32_t planeBase = PLANE_A_BASE;
    uint32_t live = 0;
    /* Disable the plane first — clears any latched display-engine fault from
     * the test scanout (i915 skl_disable_plane: CTL=0, SURF=0). Writing the
     * saved registers back while the fault state is latched does not recover
     * the panel; the plane must be taken down and re-enabled. */
    writeReg32(planeBase + PLANE_CTL_OFFSET, 0);
    writeReg32(planeBase + PLANE_SURF_OFFSET, 0);
    for (int i = 0; i < 20; i++) {
        IODelay(10);
        live = readReg32(planeBase + PLANE_SURFLIVE_OFFSET);
        if ((live & ~0xFFFU) == 0)
            break;
    }
    writeReg32(planeBase + PLANE_STRIDE_OFFSET, buf->planeSavedStride);
    writeReg32(planeBase + PLANE_SIZE_OFFSET, buf->planeSavedSize);
    writeReg32(planeBase + PLANE_SURF_OFFSET, buf->planeSavedSurf);
    if (buf->planeIsNV12) {
        writeReg32(planeBase + PLANE_OFFSET_OFFSET, buf->planeSavedOffset);
        writeReg32(planeBase + PLANE_AUX_DIST_OFFSET, buf->planeSavedAuxDist);
        writeReg32(planeBase + PLANE_AUX_OFFSET_OFFSET, buf->planeSavedAuxOffset);
        writeReg32(planeBase + PLANE_COLOR_CTL_OFFSET, buf->planeSavedColorCtl);
        buf->planeIsNV12 = false;
    }
    writeReg32(planeBase + PLANE_CTL_OFFSET, buf->planeSavedCtl);
    for (int i = 0; i < 20; i++) {
        IODelay(10);
        live = readReg32(planeBase + PLANE_SURFLIVE_OFFSET);
        if ((live & ~0xFFFU) == (buf->planeSavedSurf & ~0xFFFU))
            break;
    }
    buf->planeBound = false;
    buf->state &= ~GEM_STATE_SCANOUT; /* unbind/destroy now allowed */
    IODebug("restorePlane: 1A CTL=%X SURF=%X LIVE=%X", buf->planeSavedCtl, buf->planeSavedSurf, live);
#endif
}

bool MyIntelGPU::initDisplay(void) {
    /* Re-enabled under the existing Phase 5b gate (myintelfb) and the
     * setDisplayMode() call site. Every step below is now preserve-state
     * (power-well requests already on, CDCLK sel preserved, DPLL/DDI
     * read-only, PPS delays preserved, backlight enable bit) — the old
     * forced CDCLK sel + invented DPLL CFGCR values that made this path
     * black-screen are gone. No modeset/plane writes happen here. */
    IODebug("=== Display Init Start (preserve-state) ===");
    bool ok = true;
    if (!enableDisplayPowerWells()) {
        IODebug("Power wells PARTIAL");
        ok = false;
    }
    if (!initCDCLK()) {
        IODebug("CDCLK init FAILED");
        ok = false;
    }
    if (!initDPLL()) {
        IODebug("DPLL init FAILED");
        ok = false;
    }
    if (!initDDI()) {
        IODebug("DDI init FAILED");
        ok = false;
    }
    if (!panelPowerOn()) {
        IODebug("Panel power FAILED");
        ok = false;
    }
    if (!initBacklight()) {
        IODebug("Backlight init FAILED");
        ok = false;
    }
    dumpDisplayStatus();
    IODebug("=== Display Init %s ===", ok ? "OK" : "PARTIAL");
    return ok;
}

#pragma mark -
#pragma mark - Phase 5 — HW Acceleration

/*
 * ─────────────────────────────────────────────────────────────────
 *  bool MyIntelGPU::initHardwareAcceleration(void)
 *
 *  Initialize GPU command streamer engines for basic HW acceleration.
 *
 *  Pipeline:
 *    1. Allocate GEM buffers for RCS + BCS ring buffers
 *    2. Create RCS ring (Render Command Streamer at 0x02200 on Gen12+)
 *    3. Create BCS ring (Blitter Command Streamer at 0x22000)
 *    4. Emit initial ring NOOP commands
 *    5. Submit initial state (rings ready at RING_TAIL=0)
 *
 * Phase 6 (GGTT invalidate) registerService()
 *
 * fail start() initHardwareAcceleration
 * (kext framebuffer-only)
 *
 *  Reference: Linux intel_ring_submission_setup()
 *             xcs_resume()
 *             intel_engine_create_ring()
 *///=========================================================================

void MyIntelGPU::disablePowerGating(void) {
    if (!fRegs || !isValidRegs())
        return;
    IOLock *lock = getEngineLock();
    if (!lock)
        return;

    /* 2.0.215: same serialization as gtResetEngines — PG/RC6 teardown must
     * not race a concurrent ring kick holding the engine lock. */
    IOLockLock(lock);

    if (!forceWakeGet()) {
        IODebug("ERROR: disablePowerGating - forcewake acquire failed");
        IOLockUnlock(lock);
        return;
    }

    /* Disable Power Gating at MISCCPCTL_REG (0x9424) bit 0 (PG_DISABLE) */
    uint32_t miscC = readReg32(MISCCPCTL_REG);
    miscC |= MISCCPCTL_PG_DISABLE; /* Set bit 0 = 1 */
    writeReg32(MISCCPCTL_REG, miscC);

    /* Disable RC_CONTROL (0xA090) to ensure RC6 is off */
    writeReg32(RC_CONTROL, 0);

    /* GEN9_PG_ENABLE = 0 — gt/intel_rc6.c __intel_rc6_disable() writes 0
     * here alongside RC_CONTROL=0/RC_STATE=0 (render+media coarse PG off). */
    writeReg32(GEN9_PG_ENABLE, 0);

    IODebug("PG/RC6: Disabled (MISCCPCTL=0x%08X RC_CONTROL=0x%08X PG_ENABLE=0x%08X)", readReg32(MISCCPCTL_REG),
            readReg32(RC_CONTROL), readReg32(GEN9_PG_ENABLE));

    forceWakePut();
    IOLockUnlock(lock);
}

/*
 * ── Gen12 MOCS table (i915 gt/intel_mocs.c) ──
 *
 * RPL-U (0xA7AC) is described by i915's adl_p_info, so has_global_mocs=1 and
 * get_mocs_settings() picks gen12_mocs_table (it is not TGL/RKL):
 *   - control values -> GEN12_GLOBAL_MOCS(i) = 0x4000 + i*4  (all 64 entries)
 *   - l3cc values    -> GEN9_LNCFCMOCS(i)    = 0xB020 + i*4  (RCS only)
 * Index 2 is what our MFX/BLT command streams reference (WB L3+LLC = 0x37),
 * index 3 is the uncached entry used for blitter commands without a MOCS field.
 */
static const uint32_t kGen12MocsTable[64] = {
    0x00000037u, 0x00000037u, 0x00000037u, 0x00000005u, 0x00000005u, 0x00000037u, 0x00000017u, 0x00000017u,
    0x00000027u, 0x00000027u, 0x00000077u, 0x00000077u, 0x00000057u, 0x00000057u, 0x00000067u, 0x00000067u,
    0x00004005u, 0x00004005u, 0x00060037u, 0x00000737u, 0x00000337u, 0x00000137u, 0x000003B7u, 0x000007B7u,
    0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u,
    0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u,
    0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u,
    0x00000037u, 0x00000005u, 0x00000037u, 0x00000005u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u,
    0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000037u, 0x00000005u, 0x00000037u, 0x00000037u,
};

/* LNCFCMOCS packed values (gt/intel_mocs.c l3cc_combine): each 32-bit word
 * holds two 16-bit L3CC entries, low = even MOCS index, high = odd index;
 * _L3_CACHEABILITY(v) = v<<4, so WB(3)=0x30 and UC(1)=0x10 per half.
 * (The previous table stored unshifted 3/1 — cacheability landed in the
 * ESC/SCC bits instead of bits[5:4]. Values below are bit-exact vs the
 * gen12_mocs_table l3cc_value column, unused entries = index 2.) */
static const uint32_t kGen12L3ccTable[32] = {
    0x00300030u, 0x00100030u, 0x00100030u, 0x00300010u, 0x00300010u, 0x00300010u, 0x00300010u, 0x00300010u,
    0x00300010u, 0x00300030u, 0x00300030u, 0x00300030u, 0x00300030u, 0x00300030u, 0x00300030u, 0x00300030u,
    0x00300030u, 0x00300030u, 0x00300030u, 0x00300030u, 0x00300030u, 0x00300030u, 0x00300030u, 0x00300030u,
    0x00300030u, 0x00100010u, 0x00300030u, 0x00300030u, 0x00300030u, 0x00300030u, 0x00300010u, 0x00100010u,
};

void MyIntelGPU::applyGen12Workarounds()
{
    if (!fRegs || !isValidRegs()) {
        IODebug("Gen12WA: SKIP — MMIO not available");
        return;
    }
    if (!forceWakeGet()) {
        IODebug("Gen12WA: SKIP — forcewake failed");
        return;
    }

    /* MOCS: global table for every engine (RCS/BCS/VCS/VECS all index it).
     * GEN12_GLOBAL_MOCS(i) = 0x4000+i*4, 64 entries — values bit-exact vs
     * gen12_mocs_table in gt/intel_mocs.c (verified 64/64). Plain writes:
     * __init_mocs_table() uses intel_uncore_write_fw, not MCR. */
    for (uint32_t i = 0; i < 64; i++)
        writeReg32(0x4000u + i * 4u, kGen12MocsTable[i]);

    /* L3ALLOC (0xB134): Mesa programs 0xB0000040 (default L3 config) per
     * context; i915 never writes it and BIOS/GOP leaves a fused-config
     * value. Log the live value as evidence — not overwritten here
     * because the correct partition depends on fused slice/bank count. */
    IODebug("Gen12WA: L3ALLOC=0x%08X (BIOS-owned, preserved)", readReg32(0xB134u));

    /* init_l3cc_table: only >= 12.55 uses MCR multicast for LNCFCMOCS;
     * below that (incl. RPL-U/adl_p at 12.00) writes are plain MMIO. On GRAPHICS_VER_FULL >= 12.55
     * (XeHP-class) i915 programs LNCFCMOCS via
     * intel_gt_mcr_multicast_write_fw (init_l3cc_table), so the L3CC
     * writes must sit inside this window, not before it. Steer only around the L3CC loop. */
    const bool useMcr = (fGraphicsVer >= 0xC5);
    uint32_t mcrSaved = 0;
    if (useMcr) {
        mcrSaved = readReg32(GEN8_MCR_SELECTOR);
        writeReg32(GEN8_MCR_SELECTOR, mcrSaved | GEN11_MCR_MULTICAST);
    }

    /* L3CC table: GEN9_LNCFCMOCS(i) = 0xB020+i*4, 32 packed words. */
    for (uint32_t i = 0; i < 32; i++)
        writeReg32(0xB020u + i * 4u, kGen12L3ccTable[i]);
    if (useMcr)
        writeReg32(GEN8_MCR_SELECTOR, mcrSaved);

    /* BLIT_CCTL (BCS0 + 0x204): blitter cmds without a MOCS field use this;
     * i915 programs the uncached index (3) for both source and destination. */
    const uint32_t blitCctl = BCS0_BASE_REAL + 0x204u;
    const uint32_t blitCctlVal = (readReg32(blitCctl) & ~0x7F7Fu) | 0x606u;
    writeReg32(blitCctl, blitCctlVal);

    /* GEN7_MISCCPCTL: clear DOP clock gate for render.
     * Keep bit0 (power-gating disable) that disablePowerGating() sets. */
    const uint32_t miscCpctlVal = readReg32(MISCCPCTL_REG) & ~0x2u;
    writeReg32(MISCCPCTL_REG, miscCpctlVal);

    /* GEN10_DFR_RATIO_EN_AND_CHICKEN |= DFR_DISABLE (Wa_14011059788) */
    writeReg32(GEN10_DFR_RATIO_EN_AND_CHICKEN, readReg32(GEN10_DFR_RATIO_EN_AND_CHICKEN) | GEN12_DFR_DISABLE);

    /* Masked-register workarounds: (mask << 16) | value — the upper 16
     * bits are the write mask; omitting them makes HW ignore the write. */
    writeReg32(GEN9_CS_DEBUG_MODE1, 0x00020002u);      /* FF_DOP_CLOCK_GATE_DISABLE */
    writeReg32(GEN8_ROW_CHICKEN2, 0x42004200u);        /* DISABLE_EARLY_READ | PUSH_CONST_DEREF_HOLD_DIS */
    writeReg32(GEN10_SAMPLER_MODE, 0x80018001u);       /* ENABLE_SMALLPL | INDIRECT_STATE_BASE_ADDR_OVERRIDE */
    writeReg32(GEN9_ROW_CHICKEN4, 0x02000200u);        /* DISABLE_TDL_PUSH */
    writeReg32(GEN8_WM_CHICKEN2, readReg32(GEN8_WM_CHICKEN2) | GEN12_WAIT_ON_DEPTH_STALL_DISABLE);

    /* Non-masked registers */
    writeReg32(GEN7_FF_THREAD_MODE, readReg32(GEN7_FF_THREAD_MODE) | GEN12_FF_TESSELATION_DOP_GATE_DISABLE);
    writeReg32(GEN7_FF_SLICE_CS_CHICKEN1, 0x40004000u); /* GEN9_FFSC_PERCTX_PREEMPT_CTRL */
    writeReg32(RING_PSMI_CTL_RCS, 0x10801080u);         /* WAIT_FOR_EVENT_POWER_DOWN_DISABLE | RC_SEMA_IDLE_MSG_DISABLE */

    forceWakePut();

    IODebug("Gen12WA: MOCS 64 + L3CC 32 programmed · BLIT_CCTL=0x%08X · MISCCPCTL=0x%08X · DFR=0x%08X",
            blitCctlVal, miscCpctlVal, readReg32(GEN10_DFR_RATIO_EN_AND_CHICKEN));
}

bool MyIntelGPU::rpsInitHardware(void) {
    if (!fRegs || !isValidRegs()) {
        IODebug("RPS: SKIP — MMIO not available");
        return false;
    }

    unsigned int norps = 0;
    bool disabled = PE_parse_boot_argn("-myigpu_norps", &norps, sizeof(norps)) ||
                    (PE_parse_boot_argn("myigpu_norps", &norps, sizeof(norps)) && norps != 0);
    unsigned int rpsOn = 0;
    bool requested = PE_parse_boot_argn("myigpu_rps", &rpsOn, sizeof(rpsOn)) && rpsOn != 0;
    if (!requested)
        requested = PE_parse_boot_argn("-myigpu_rps", &rpsOn, sizeof(rpsOn));
    if (disabled || !requested) {
        if (disabled) {
            IODebug("RPS: disabled by -myigpu_norps");
            setProperty("RPS-Status", "DISABLED (boot-arg)");
        } else {
            IODebug("RPS: disabled by default (firmware-managed)");
            setProperty("RPS-Status", "DISABLED (default firmware-managed)");
        }
        return false;
    }

    if (!forceWakeGet()) {
        IODebug("RPS: SKIP — forcewake not acked");
        setProperty("RPS-Status", "FAILED (forcewake)");
        return false;
    }

    uint32_t rpStateCap = readReg32(GEN6_RP_STATE_CAP);
    uint32_t freqInfoRec = readReg32(GEN10_FREQ_INFO_REC);
    uint32_t rp0Hw = (rpStateCap & 0xFFu) * 3u;
    uint32_t rp1Hw = ((freqInfoRec >> 8) & 0xFFu) * 3u;
    uint32_t rpnHw = ((rpStateCap >> 16) & 0xFFu) * 3u;
    uint32_t rp0Mhz = myintelRpsMhzFromHw(rp0Hw);
    uint32_t rp1Mhz = myintelRpsMhzFromHw(rp1Hw);
    uint32_t rpnMhz = myintelRpsMhzFromHw(rpnHw);

    IODebug("MyIntelGPU: [rps] caps RP_STATE_CAP=0x%08X FREQ_INFO_REC=0x%08X "
          "hw=%u/%u/%u MHz=%u/%u/%u\n",
          rpStateCap, freqInfoRec, rp0Hw, rp1Hw, rpnHw, rp0Mhz, rp1Mhz, rpnMhz);

    if (rp0Mhz == 0 || rp1Mhz == 0 || rpnMhz == 0 || rp0Mhz < rp1Mhz || rp1Mhz < rpnMhz ||
        rp0Mhz <= rpnMhz) {
        IODebug("RPS: invalid caps (RP0=%u RP1=%u RPn=%u) — leaving disabled", rp0Mhz, rp1Mhz, rpnMhz);
        setProperty("RPS-Status", "UNAVAILABLE (bad caps)");
        forceWakePut();
        return false;
    }

    fRpsRp0Mhz = rp0Mhz;
    fRpsRp1Mhz = rp1Mhz;
    fRpsRpnMhz = rpnMhz;
    fRpsReqMhz = rp1Mhz;

    /* RP0 boost support: an IRQ-safe request lock plus a one-shot timer that
     * returns the request to RP1 after the hold window expires. */
    fRpsLock = IOSimpleLockAlloc();
    if (fRpsLock) {
        fRpsIdleTimer = IOTimerEventSource::timerEventSource(this, &MyIntelGPU::sRpsIdleTimerFired);
        IOWorkLoop *wl = getWorkLoop();
        if (!fRpsIdleTimer || !wl || wl->addEventSource(fRpsIdleTimer) != kIOReturnSuccess) {
            if (fRpsIdleTimer) {
                fRpsIdleTimer->release();
                fRpsIdleTimer = NULL;
            }
            IODebug("RPS: boost timer unavailable");
        }
    } else {
        IODebug("RPS: boost lock alloc failed");
    }

    /* No GTPM handler is installed in this slice. Mask the host PM events
     * (GEN11 PM bits live in the upper 16 bits of the GPM WGBOXPERF pair)
     * so the hardware governor can run without an unserviced IRQ source. */
    writeReg32(GEN6_PMINTRMSK, 0xFFFFFFFFu);
    uint32_t pmIer = readReg32(GEN11_GPM_WGBOXPERF_INTR_ENABLE);
    writeReg32(GEN11_GPM_WGBOXPERF_INTR_ENABLE, pmIer & 0xFFFFu);
    uint32_t pmImr = readReg32(GEN11_GPM_WGBOXPERF_INTR_MASK);
    writeReg32(GEN11_GPM_WGBOXPERF_INTR_MASK, (pmImr & 0xFFFFu) | 0xFFFF0000u);

    /* i915 gen9_rps_enable() + rps_reset() → rps_set(min) → LOW_POWER
     * EI/thresholds, then the unpark RPe request. */
    writeReg32(GEN6_RP_IDLE_HYSTERSIS, 0xA);
    writeReg32(GEN6_RP_UP_EI, myintelRpsPmInterval(16000ULL * 1000ULL));
    writeReg32(GEN6_RP_UP_THRESHOLD, myintelRpsPmInterval(16000ULL * 95ULL * 10ULL));
    writeReg32(GEN6_RP_DOWN_EI, myintelRpsPmInterval(32000ULL * 1000ULL));
    writeReg32(GEN6_RP_DOWN_THRESHOLD, myintelRpsPmInterval(32000ULL * 85ULL * 10ULL));
    writeReg32(GEN6_RP_CONTROL, GEN6_RP_MEDIA_HW_NORMAL_MODE | GEN6_RP_MEDIA_IS_GFX | GEN6_RP_ENABLE |
                                   GEN6_RP_UP_BUSY_AVG | GEN6_RP_DOWN_IDLE_AVG);
    writeReg32(GEN6_RPNSWREQ, GEN9_FREQUENCY(rp1Hw));
    IODelay(1000);

    uint32_t rpstat = readReg32(GEN12_RPSTAT1);
    uint32_t cagfHw = (rpstat & GEN12_CAGF_MASK) >> GEN12_CAGF_SHIFT;
    uint32_t curMhz = myintelRpsMhzFromHw(cagfHw);

    fRpsEnabled = true;

    setProperty("RPS-Status", "ENABLED");
    setProperty("RPS-RP0-MHz", rp0Mhz, 32);
    setProperty("RPS-RP1-MHz", rp1Mhz, 32);
    setProperty("RPS-RPn-MHz", rpnMhz, 32);
    setProperty("RPS-Request-MHz", rp1Mhz, 32);
    setProperty("RPS-Current-MHz", curMhz, 32);
    forceWakePut();
    return true;
}

void MyIntelGPU::rpsSetRequestMhz(uint32_t mhz) {
    if (!fRpsEnabled || !fRpsLock || !fRegs || !isValidRegs())
        return;

    uint32_t currentMhz = 0;
    bool changed = false;
    IOSimpleLockLock(fRpsLock);
    if (fRpsReqMhz != mhz) {
        fRpsReqMhz = mhz;
        writeReg32(GEN6_RPNSWREQ, GEN9_FREQUENCY(myintelRpsHwFromMhz(mhz)));
        const uint32_t rpstat = readReg32(GEN12_RPSTAT1);
        currentMhz = myintelRpsMhzFromHw((rpstat & GEN12_CAGF_MASK) >> GEN12_CAGF_SHIFT);
        changed = true;
    }
    IOSimpleLockUnlock(fRpsLock);

    if (!changed)
        return;
    IODebug("RPS: request=%u MHz current=%u MHz", mhz, currentMhz);
    if (!fInIrqContext) {
        setProperty("RPS-Request-MHz", mhz, 32);
        setProperty("RPS-Current-MHz", currentMhz, 32);
    }
}

void MyIntelGPU::rpsNotifyEngineActivity(void) {
    if (!fRpsEnabled || !fRpsIdleTimer)
        return;
    rpsSetRequestMhz(fRpsRp0Mhz);
    if (!fInIrqContext)
        fRpsIdleTimer->setTimeoutMS(kRpsBoostHoldMs);
}

void MyIntelGPU::sRpsIdleTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    MyIntelGPU *self = OSDynamicCast(MyIntelGPU, owner);
    if (self)
        self->rpsIdleTimerFired(sender);
}

void MyIntelGPU::rpsIdleTimerFired(IOTimerEventSource *sender) {
    if (!fRpsEnabled)
        return;
    if ((fRingRCS && (fRingRCS->workPending || fRingRCS->pendingCount)) ||
        (fRingBCS && (fRingBCS->workPending || fRingBCS->pendingCount)) ||
        (fRingVCS && (fRingVCS->workPending || fRingVCS->pendingCount)) ||
        (fRingVCS2 && (fRingVCS2->workPending || fRingVCS2->pendingCount))) {
        if (sender)
            sender->setTimeoutMS(kRpsBoostHoldMs);
        return;
    }
    rpsSetRequestMhz(fRpsRp1Mhz);
    if (sender)
        sender->cancelTimeout();
}

void MyIntelGPU::rpsDisableHardware(void) {
    if (!fRpsEnabled)
        return;

    fRpsEnabled = false;
    if (fRpsIdleTimer) {
        fRpsIdleTimer->cancelTimeout();
        if (fWorkLoop)
            fWorkLoop->removeEventSource(fRpsIdleTimer);
        fRpsIdleTimer->release();
        fRpsIdleTimer = NULL;
    }
    if (fRpsLock) {
        IOSimpleLockFree(fRpsLock);
        fRpsLock = NULL;
    }

    if (fRegs && isValidRegs() && forceWakeGet()) {
        writeReg32(GEN6_RP_CONTROL, 0);
        writeReg32(GEN6_PMINTRMSK, 0xFFFFFFFFu);
        forceWakePut();
    }
    IODebug("RPS: disabled (RP_CONTROL=0)");
}

/*
 * ─────────────────────────────────────────────────────────────────
 *  bool MyIntelGPU::gtResetEngines(void)
 *
 *  Full GT engine reset before execlist init.  Mirrors i915
 *  gt_sanitize() boot path (intel_gt_pm.c) → intel_gt_reset_all_engines()
 *  → gen8_reset_engines() (intel_reset.c):
 *
 *    1. per-engine gen8_engine_reset_prepare(): RING_RESET_CTL handshake —
 *       assert REQUEST_RESET (masked), wait READY_TO_RESET (700ms)
 *    2. gen6_hw_domain_reset(): write GEN6_GDRST = GEN11_GRDOM_FULL (0x1),
 *       poll until GDRST reads 0 (2000ms), loops=2 on ver<12.70 (RPL),
 *       then udelay(50)
 *    3. per-engine gen8_engine_reset_cancel(): deassert REQUEST_RESET
 *
 *  HW rejects execlist contexts unless engines start from a known
 *  reset state (observed EXECLIST_STATUS ACTIVE=0, CSB write ptr=0).
 *///=========================================================================

bool MyIntelGPU::gtResetEngines(void) {
    if (!fRegs || !isValidRegs()) {
        IODebug("GT Reset: SKIP — MMIO not available");
        return false;
    }

    IOLock *lock = getEngineLock();
    if (!lock) {
        IODebug("GT Reset: SKIP — engine lock not available");
        return false;
    }

    /* 2.0.215: serialize the whole handshake against IRQ-workloop kicks and
     * power-state transitions — a concurrent forcewake put or ring kick
     * would drop ELSP/reset writes mid-sequence (E2: WindowServer power
     * flap raced the wake). */
    IOLockLock(lock);

    /* i915 gt_sanitize() holds FORCEWAKE_ALL across the whole reset sequence
     * (intel_gt_pm.c: forcewake_get before engine prepare, put at the end).
     * RING_RESET_CTL is in the GT power well — without wake held, writes are
     * gated by RC6 and silently dropped, making the reset a no-op. */
    if (!forceWakeGet()) {
        IODebug("GT Reset: SKIP — forcewake acquire failed (reset would be dropped)");
        IOLockUnlock(lock);
        return false;
    }

    IODebug("GT Reset: begin (GDRST before=0x%08X)", readReg32(GDRST_REG));

    const uint32_t engineBases[2] = {RCS0_BASE_REAL, BCS0_BASE_REAL};
    const char *engineNames[2] = {"RCS", "BCS"};
    bool allReady = true;

    /* ── 1. per-engine RING_RESET_CTL handshake (gen8_engine_reset_prepare) ── */
    for (int e = 0; e < 2; e++) {
        uint32_t reg = engineBases[e] + RING_RESET_CTL_OFFSET;
        uint32_t ack = readReg32(reg);
        IODebug("GT Reset: %s RING_RESET_CTL=0x%X (req=%u ready=%u cat=%u)", engineNames[e], ack, (ack >> 0) & 1u,
                (ack >> 1) & 1u, (ack >> 2) & 1u);

        uint32_t request, mask, want;
        if (ack & RESET_CTL_CAT_ERROR) {
            /* Catastrophic errors bypass the ready sequence (HAS#396813) */
            request = RESET_CTL_CAT_ERROR;
            mask = RESET_CTL_CAT_ERROR;
            want = 0;
            ack = 0;
        } else if (!(ack & RESET_CTL_READY_TO_RESET)) {
            request = RESET_CTL_REQUEST_RESET;
            mask = RESET_CTL_READY_TO_RESET;
            want = RESET_CTL_READY_TO_RESET;
            ack = RESET_CTL_READY_TO_RESET;
        } else {
            IODebug("GT Reset: %s already ready-to-reset", engineNames[e]);
            continue;
        }

        /* Wa_22011802037 sequence (intel_engine_cs.c:1631-1648): STOP_RING
         * masked-enable in RING_MI_MODE (bit8: 0x01000100), then prefetch
         * disable masked in RING_MODE_GEN7 (bit10: 0x04000400), then wait
         * for MODE_IDLE (MI_MODE bit9) before the reset request. */
        writeReg32(engineBases[e] + RING_MI_MODE_REG_OFFSET, 0x01000100u);
        writeReg32(engineBases[e] + RING_MODE_GEN7_OFFSET, 0x04000400u);
        {
            bool idle = false;
            for (int w = 0; w < 10000; w++) {
                if (readReg32(engineBases[e] + RING_MI_MODE_REG_OFFSET) & (1u << 9)) {
                    idle = true;
                    break;
                }
                IODelay(10);
            }
            (void)readReg32(engineBases[e] + RING_MI_MODE_REG_OFFSET); /* posting read */
            IODebug("GT Reset: %s MODE_IDLE %s", engineNames[e], idle ? "reached" : "TIMEOUT");
        }

        writeReg32(reg, RESET_CTL_MASKED_ENABLE(request));

        bool ok = false;
        for (int i = 0; i < 70000; i++) { /* 700ms @ 10us */
            uint32_t v = readReg32(reg);
            if ((v & mask) == want) {
                ok = true;
                break;
            }
            IODelay(10);
        }
        if (!ok) {
            IODebug("GT Reset: WARNING — %s reset request timeout "
                    "{req=0x%X, RESET_CTL=0x%X}",
                    engineNames[e], request, readReg32(reg));
            allReady = false;
        } else {
            IODebug("GT Reset: %s ready-to-reset acked (RESET_CTL=0x%X)", engineNames[e], readReg32(reg));
        }
    }

    /* ── 2. GDRST = GEN11_GRDOM_FULL, poll until 0 (gen6_hw_domain_reset) ── */
    int loops = 2; /* GRAPHICS_VER_FULL < 12.70 → 2 (RPL = 12.55) */
    int err = 1;
    do {
        writeReg32(GDRST_REG, GDRST_GRDOM_FULL);
        err = 1;
        for (int i = 0; i < 200000; i++) { /* 2000ms @ 10us */
            if ((readReg32(GDRST_REG) & GDRST_GRDOM_FULL) == 0) {
                err = 0;
                break;
            }
            IODelay(10);
        }
    } while (err == 0 && --loops);
    IODelay(50); /* udelay(50) settle after ack */

    if (err) {
        IODebug("GT Reset: WARNING — GDRST wait failed (GDRST=0x%08X)", readReg32(GDRST_REG));
        allReady = false;
    } else {
        IODebug("GT Reset: GDRST acked (GDRST after=0x%08X)", readReg32(GDRST_REG));
    }

    /* ── 2b. clear error registers (intel_gt_clear_error_registers) ── */
    writeReg32(PGTBL_ER_REG, 0);
    {
        const uint32_t errBases[] = {RCS0_BASE_REAL, BCS0_BASE_REAL, VCS0_BASE_REAL, VCS2_BASE_REAL, VECS0_BASE_REAL};
        for (uint32_t b = 0; b < sizeof(errBases) / sizeof(errBases[0]); b++)
            writeReg32(errBases[b] + RING_EIR_OFFSET, ~0u); /* RING_EIR: write-1-to-clear */
    }

    /* ── 3. per-engine deassert REQUEST_RESET (gen8_engine_reset_cancel) ── */
    for (int e = 0; e < 2; e++) {
        uint32_t reg = engineBases[e] + RING_RESET_CTL_OFFSET;
        writeReg32(reg, RESET_CTL_MASKED_DISABLE(RESET_CTL_REQUEST_RESET));
        IODebug("GT Reset: %s REQUEST_RESET cleared (RESET_CTL=0x%X)", engineNames[e], readReg32(reg));
    }

    IODebug("GT Reset: done (ok=%s)", allReady ? "yes" : "no");

    forceWakePut();
    IOLockUnlock(lock);
    return allReady;
}

bool MyIntelGPU::initHardwareAcceleration(void) {
    IODebug("=== HW Accel Init Start ===");

    if (!fRegs || !isValidRegs()) {
        IODebug("HW Accel: SKIP — MMIO not available");
        return false;
    }

    if (!fGsm || fGttTotal == 0) {
        /* Lazy init — covers the case where Phase 6 ordering failed. */
        IODebug("HW Accel: GGTT not ready — attempting lazy init");
        if (!ggttInitHardware() || !fGsm || fGttTotal == 0) {
            IODebug("HW Accel: SKIP — GGTT not available");
            return false;
        }
    }

    /* Phase B: Disable Power Gating and RC6 early */
    disablePowerGating();

    /*
     * ── Step 0: Allocate Ring Callbacks ──
     */
    fRingCallbacks = (MyIntelRingCallbacks *)IOMalloc(sizeof(MyIntelRingCallbacks));
    if (!fRingCallbacks) {
        IODebug("HW Accel: ERROR — failed to allocate callbacks");
        return false;
    }

    fRingCallbacks->context = this;
    fRingCallbacks->readReg32 = _readReg32;
    fRingCallbacks->writeReg32 = _writeReg32;
    fRingCallbacks->gemAlloc = _gemAlloc;
    fRingCallbacks->gemFree = _gemFree;
    fRingCallbacks->gemGetOffset = _gemGetOffset;
    fRingCallbacks->gemGetVAddr = _gemGetVAddr;
    fRingCallbacks->gemGetPagesPhys = _gemGetPagesPhys;
    fRingCallbacks->fwGet = _forceWakeGet;
    fRingCallbacks->fwPut = _forceWakePut;
    fRingCallbacks->inIrqContext = _inIrqContext;
    fRingCallbacks->clflush = _clflush;

    /*
     * ── Step 1: Allocate GEM buffer for RCS ring ──
     */
    IODebug("HW Accel: Allocating RCS ring buffer...");

    fGemRingRCS = gemBufferCreate(GEM_RING_SIZE, GEM_FLAG_RING | GEM_FLAG_CPU_WRITE, (uint32_t *)fGsm, fGttTotal,
                                  (void *)fApertureVA, fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, this);

    if (!fGemRingRCS) {
        IODebug("HW Accel: RCS ring GEM alloc failed");
        goto cleanup_callbacks;
    }

    /*
     * ── Step 2: Create RCS Ring ──
     */
    IODebug("HW Accel: pre-ring FW_ACK_GT=0x%08X GDRST=0x%08X CORE_STATUS=0x%08X", readReg32(FORCEWAKE_ACK_GT),
            readReg32(GDRST_REG), readReg32(GT_CORE_STATUS_REG));

    /* GuC ownership probe (i915 intel_guc_reg.h): if GuC fw is running
     * (uKernel state) and WOPCM locked, GuC owns the engines → ELSP
     * execlist submission is ignored by HW. */
    {
        uint32_t gucStatus = readReg32(GUC_STATUS_REG);
        uint32_t wopcmSize = readReg32(GUC_WOPCM_SIZE_REG);
        uint32_t wopcmOffset = readReg32(DMA_GUC_WOPCM_OFFSET_REG);
        IODebug("HW Accel: GUC_STATUS=%X MIA=%d rom=%X uk=%X mia=%X auth=%d", gucStatus,
                (gucStatus & GS_MIA_IN_RESET) != 0, (gucStatus & GS_BOOTROM_MASK) >> GS_BOOTROM_SHIFT,
                (gucStatus & GS_UKERNEL_MASK) >> GS_UKERNEL_SHIFT, (gucStatus & GS_MIA_MASK) >> GS_MIA_SHIFT,
                (gucStatus & GS_AUTH_STATUS_MASK) >> GS_AUTH_STATUS_SHIFT);
        IODebug("HW Accel: pre-ring WOPCM_SIZE=0x%08X (locked=%d) DMA_OFFSET=0x%08X (valid=%d)", wopcmSize,
                (wopcmSize & GUC_WOPCM_SIZE_LOCKED) != 0, wopcmOffset, (wopcmOffset & GUC_WOPCM_OFFSET_VALID) != 0);
    }

    /* Full GT engine reset (i915 gt_sanitize boot path) — HW rejects
     * execlist contexts unless engines start from a known reset state. */
    gtResetEngines();

    IODebug("HW Accel: Creating RCS ring (mmio_base=0x%X)...", RCS0_BASE_REAL);

    fRingRCS = ringCreate(kMyIntelEngineRCS, RCS0_BASE_REAL, GEM_RING_SIZE, fRingCallbacks);

    if (!fRingRCS) {
        IODebug("HW Accel: WARNING — RCS ring init failed, continuing");
        IOLog("RCS fail\n");
        setProperty("RCS-Status", "FAILED");
        goto cleanup_rcs_gem;
    }

    IODebug("HW Accel: RCS ring created OK (ggttOffset=0x%X, vaddr=%p)", fRingRCS->ggttOffset, fRingRCS->vaddr);
    setProperty("RCS-Status", "CREATE OK");
    setProperty("RCS-GGTT", fRingRCS->ggttOffset, 32);
    setProperty("RCS-MMIO", fRingRCS->mmioBase, 32);

    /*
     * ── Step 3: Allocate GEM buffer for BCS ring ──
     */
    IODebug("HW Accel: Allocating BCS ring buffer...");

    fGemRingBCS = gemBufferCreate(GEM_RING_SIZE, GEM_FLAG_RING | GEM_FLAG_CPU_WRITE, (uint32_t *)fGsm, fGttTotal,
                                  (void *)fApertureVA, fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, this);

    if (!fGemRingBCS) {
        IODebug("HW Accel: BCS ring GEM alloc failed");
        setProperty("BCS0RingStatus", "GEM ALLOC FAILED");
        goto skip_bcs;
    }

    /*
     * ── Step 4: Create BCS Ring ──
     */
    IODebug("HW Accel: Creating BCS ring (mmio_base=0x%X)...", BCS0_BASE_REAL);

    fRingBCS = ringCreate(kMyIntelEngineBCS, BCS0_BASE_REAL, GEM_RING_SIZE, fRingCallbacks);
    if (!fRingBCS) {
        /* Deep-RC6 / power-well transients were the historical BCS bring-up
         * failure: give the engine one settle window and retry once. */
        IODebug("HW Accel: BCS ring init failed — retry after 2ms settle");
        IODelay(2000);
        fRingBCS = ringCreate(kMyIntelEngineBCS, BCS0_BASE_REAL, GEM_RING_SIZE, fRingCallbacks);
    }

    if (!fRingBCS) {
        IODebug("HW Accel: BCS ring init failed (2 attempts)");
        setProperty("BCS0RingStatus", "RING CREATE FAILED");
        goto skip_bcs;
    }

    IODebug("HW Accel: BCS ring created OK (ggttOffset=0x%X, vaddr=%p)", fRingBCS->ggttOffset, fRingBCS->vaddr);
    setProperty("BCS0RingStatus", fRingBCS->lrcInited ? "CREATE OK (LRC)" : "CREATE OK (NO LRC)");

skip_bcs:

    /*
     * ── Step 4.5: Allocate GEM buffer for VCS ring ──
     */
    IODebug("HW Accel: Allocating VCS ring buffer (base=0x%X)...", VCS0_BASE_REAL);

    fGemRingVCS = gemBufferCreate(GEM_RING_SIZE, GEM_FLAG_RING | GEM_FLAG_CPU_WRITE, (uint32_t *)fGsm, fGttTotal,
                                  (void *)fApertureVA, fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, this);

    if (!fGemRingVCS) {
        IODebug("HW Accel: VCS ring GEM alloc failed");
        goto skip_vcs;
    }

    /*
     * ── Step 4.6: Create VCS Ring ──
     */
    IODebug("HW Accel: Creating VCS ring (mmio_base=0x%X)...", VCS0_BASE_REAL);

    fRingVCS = ringCreate(kMyIntelEngineVCS, VCS0_BASE_REAL, GEM_RING_SIZE, fRingCallbacks);

    if (!fRingVCS) {
        IODebug("HW Accel: VCS ring init failed");
        goto cleanup_vcs_gem;
    }

    IODebug("HW Accel: VCS ring created OK (ggttOffset=0x%X, vaddr=%p)", fRingVCS->ggttOffset, fRingVCS->vaddr);

skip_vcs:

    /*
     * ── Step 4.7: Create the second i915-enumerated RPL-U VDBOX (VCS2) ──
     * Keep this separate from VCS0 so status, submission, and recovery can
     * target the physical engine independently. Do not probe VCS1 or VCS3.
     */
    if (fDeviceID == 0xA7AC) {
        fGemRingVCS2 = gemBufferCreate(GEM_RING_SIZE, GEM_FLAG_RING | GEM_FLAG_CPU_WRITE, (uint32_t *)fGsm, fGttTotal,
                                       (void *)fApertureVA, fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, this);

        if (fGemRingVCS2) {
            fRingVCS2 = ringCreate(kMyIntelEngineVCS, VCS2_BASE_REAL, GEM_RING_SIZE, fRingCallbacks,
                                   2); /* i915 hardware engine ID is VCS2; UABI calls it vcs1 */
            if (!fRingVCS2) {
                gemBufferDestroy(fGemRingVCS2, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
                fGemRingVCS2 = NULL;
                IODebug("HW Accel: VCS2 ring init failed");
            } else {
                IODebug("HW Accel: VCS2 ring created OK (base=0x%X ggtt=0x%X)", VCS2_BASE_REAL, fRingVCS2->ggttOffset);
            }
        } else {
            IODebug("HW Accel: VCS2 ring GEM alloc failed");
        }
    }

    /*
     * ── Step 4.8: Create VECS0 (VEBOX) ring ──
     * i915 pairs every VDBOX with a VEBOX (VECS instance 0 at 0x1C8000,
     * class VIDEO_ENHANCEMENT=2 — MyIntelRing.cpp:1206). Previously no ring
     * was ever created, so ioreg reported VECS0RingInitialized=No. Bring-up
     * mirrors VCS2 exactly (own GEM + ring, sub guard fDeviceID 0xA7AC); a
     * failure here is non-fatal.
     */
    if (fDeviceID == 0xA7AC) {
        fGemRingVECS = gemBufferCreate(GEM_RING_SIZE, GEM_FLAG_RING | GEM_FLAG_CPU_WRITE, (uint32_t *)fGsm, fGttTotal,
                                       (void *)fApertureVA, fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, this);

        if (fGemRingVECS) {
            fRingVECS = ringCreate(kMyIntelEngineVECS, VECS0_BASE_REAL, GEM_RING_SIZE, fRingCallbacks);
            if (!fRingVECS) {
                gemBufferDestroy(fGemRingVECS, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
                fGemRingVECS = NULL;
                IODebug("HW Accel: VECS0 ring init failed");
            } else {
                IODebug("HW Accel: VECS0 ring created OK (base=0x%X ggtt=0x%X)", VECS0_BASE_REAL, fRingVECS->ggttOffset);
            }
        } else {
            IODebug("HW Accel: VECS0 ring GEM alloc failed");
        }
    }

    /*
     * ── Step 5: Emit initial NOOPs and flush ──
     *
     * ring :
     *    1. MI_FLUSH_DW (flush caches)
     *    2. MI_USER_INTERRUPT (test interrupt)
     *    3. MI_NOOP (pad)
     *
     * submit GPU tail=tail
     */
    /* ── Gen12 MOCS + GT/RCS workarounds (i915 parity for adl_p_info) ── */
    applyGen12Workarounds();

    /* Context-level workarounds are masked-register MI_LRI writes on RCS0
     * (i915 gen12_ctx_workarounds_init). They must run inside our context, so
     * they go into the ring before the first submit below. MCR-only registers
     * are handled in applyGen12Workarounds() because MCR steering cannot be
     * expressed from a batch buffer. */
    if (fRingRCS && ringIsInitialized(fRingRCS)) {
        const uint32_t ctxWa[] = {
            MI_NOOP,              /* i915: HW ignores LRI without a leading NOOP */
            MI_LOAD_REGISTER_IMM(8),
            0x7304u, 0x02000200u, /* COMMON_SLICE_CHICKEN3: disable CPS-aware color pipe */
            0x2580u, 0x00060002u, /* CS_CHICKEN1: preempt at thread-group level */
            0x6604u, 0xE0040000u, /* FF_MODE2: TDS_TIMER=4, GS_TIMER=224 (write-only) */
            0x7018u, 0x20002000u, /* HIZ_CHICKEN: depth test LE/GE optimization off */
            0x7300u, 0x00400040u, /* COMMON_SLICE_CHICKEN4: TDC load balancing off */
            0x7010u, 0x40004000u, /* COMMON_SLICE_CHICKEN1: RHWO optimization disable (Wa_1508744258, Mesa) */
            0x20D8u, 0x00100010u, /* CS_DEBUG_MODE2: constant-buffer addr offset disable (Mesa) */
            0x7008u, 0x04000400u, /* GT_MODE: binding-table alignment BTP_18_8 (Mesa iris) */
        };
        if (!ringEmitRaw(fRingRCS, ctxWa, (uint32_t)(sizeof(ctxWa) / sizeof(ctxWa[0]))))
            IODebug("Gen12WA: context MI_LRI emit failed");
        else
            IODebug("Gen12WA: context MI_LRI emitted (%u dwords)", (uint32_t)(sizeof(ctxWa) / sizeof(ctxWa[0])));
    }

    if (fRingRCS && ringIsInitialized(fRingRCS)) {
        IODebug("HW Accel: Emitting RCS init commands...");

        /* Flush caches */
        if (!ringEmitFlushDW(fRingRCS, true, true)) {
            IODebug("HW Accel: RCS flush emit failed (non-fatal)");
        }

        /* Pad + interrupt */
        ringEmitNOOP(fRingRCS);
        ringEmitUserInterrupt(fRingRCS);

        /* Submit to GPU */
        ringSubmit(fRingRCS, fRingCallbacks);
        IODebug("HW Accel: RCS init commands submitted (tail=%u)", fRingRCS->tail);
    }

    if (fRingBCS && ringIsInitialized(fRingBCS)) {
        IODebug("HW Accel: Emitting BCS init commands...");

        ringEmitFlushDW(fRingBCS, true, true);
        ringEmitNOOP(fRingBCS);
        ringEmitUserInterrupt(fRingBCS);

        ringSubmit(fRingBCS, fRingCallbacks);
        IODebug("HW Accel: BCS init commands submitted (tail=%u)", fRingBCS->tail);
    }

    if (fRingVCS && ringIsInitialized(fRingVCS)) {
        IODebug("HW Accel: Emitting VCS init commands...");

        ringEmitFlushDW(fRingVCS, false, true);
        ringEmitNOOP(fRingVCS);
        ringEmitUserInterrupt(fRingVCS);

        ringSubmit(fRingVCS, fRingCallbacks);
        IODebug("HW Accel: VCS init commands submitted (tail=%u)", fRingVCS->tail);
    }
    if (fRingVCS2 && ringIsInitialized(fRingVCS2)) {
        IODebug("HW Accel: Emitting VCS2 init commands...");
        ringEmitFlushDW(fRingVCS2, false, true);
        ringEmitNOOP(fRingVCS2);
        ringEmitUserInterrupt(fRingVCS2);
        ringSubmit(fRingVCS2, fRingCallbacks);
        IODebug("HW Accel: VCS2 init commands submitted (tail=%u)", fRingVCS2->tail);
    }
    if (fRingVECS && ringIsInitialized(fRingVECS)) {
        IODebug("HW Accel: Emitting VECS0 init commands...");
        ringEmitFlushDW(fRingVECS, false, true);
        ringEmitNOOP(fRingVECS);
        ringEmitUserInterrupt(fRingVECS);
        ringSubmit(fRingVECS, fRingCallbacks);
        IODebug("HW Accel: VECS0 init commands submitted (tail=%u)", fRingVECS->tail);
    }

    /* Ring fetch runs inside the context's PPGTT (LEGACY_64B): map each
     * ring's backing pages into the identity window — otherwise the very
     * first command fetch hits a not-present PTE (ESR bit0, HEAD frozen,
     * element queued forever — case file a272fd1). */
    {
        const struct {
            void *buf;
            MyIntelRing *ring;
            const char *nm;
        } ringMaps[] = {
            {fGemRingRCS, fRingRCS, "RCS"},
            {fGemRingBCS, fRingBCS, "BCS"},
            {fGemRingVCS, fRingVCS, "VCS"},
            {fGemRingVCS2, fRingVCS2, "VCS2"},
            {fGemRingVECS, fRingVECS, "VECS"},
        };
        for (auto &rm : ringMaps) {
            if (!rm.buf || !rm.ring || !rm.ring->lrcInited)
                continue;
            const uint64_t *ph = _gemGetPagesPhys(this, rm.buf);
            uint32_t pages = rm.buf ? ((MyIntelGEMBuffer *)rm.buf)->size / 0x1000u : 0;
            if (ph && pages && lrcMapBatchPages(rm.ring, rm.ring->ggttOffset, ph, pages))
                IODebug("HW Accel: %s ring %u pages mapped into PPGTT", rm.nm, pages);
            else
                IODebug("HW Accel: %s ring PPGTT map FAILED (ph=%p pages=%u)", rm.nm, ph, pages);
        }
    }

    /* Gen12 per-engine TLB invalidate after the identity PPGTT maps above
     * (intel_tlb.c mmio_invalidate_full, 0xCED8-0xCEEC). Init-time only. */
    gtInvalidateTlbFull();

    /* Pin one forcewake reference for the driver's lifetime. Measured on
     * hardware (bcs_scale): releasing forcewake after each submission lets the
     * GT power-gate, and the next ACK needs ~7.4ms of 10us polling — that was
     * the flat per-ioctl floor from 0.02MB to 8.3MB. i915 holds forcewake
     * across a batch of operations rather than per submission. */
    if (forceWakeGet()) {
        fFWPinned = true;
    }

    rpsInitHardware();

    fAccelInitialized = true;
    IODebug("=== HW Accel Init %s (RCS=%s BCS=%s VCS0=%s VCS2=%s) ===",
            (fRingRCS && fRingBCS && fRingVCS && fRingVCS2) ? "OK" : "OK (partial)", fRingRCS ? "yes" : "no",
            fRingBCS ? "yes" : "no", fRingVCS ? "yes" : "no", fRingVCS2 ? "yes" : "no");
    return (fRingRCS != NULL || fRingBCS != NULL || fRingVCS != NULL || fRingVCS2 != NULL);

    /*
     * ── Cleanup on failure ──
     */
cleanup_vcs_gem:
    if (fRingVECS) {
        ringDestroy(fRingVECS, fRingCallbacks);
        fRingVECS = NULL;
    }
    if (fGemRingVECS) {
        gemBufferDestroy(fGemRingVECS, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fGemRingVECS = NULL;
    }
    if (fRingVCS2) {
        ringDestroy(fRingVCS2, fRingCallbacks);
        fRingVCS2 = NULL;
    }
    if (fGemRingVCS2) {
        gemBufferDestroy(fGemRingVCS2, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fGemRingVCS2 = NULL;
    }
    if (fGemRingVCS) {
        gemBufferDestroy(fGemRingVCS, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fGemRingVCS = NULL;
    }
    /* Fall through */

cleanup_bcs_gem:
    if (fGemRingBCS) {
        gemBufferDestroy(fGemRingBCS, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fGemRingBCS = NULL;
    }
    /* Fall through */

cleanup_rcs_gem:
    if (fRingRCS) {
        ringDestroy(fRingRCS, fRingCallbacks);
        fRingRCS = NULL;
    }
    if (fGemRingRCS) {
        gemBufferDestroy(fGemRingRCS, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fGemRingRCS = NULL;
    }
    /* Fall through */

cleanup_callbacks:
    if (fRingCallbacks) {
        IOFree(fRingCallbacks, sizeof(MyIntelRingCallbacks));
        fRingCallbacks = NULL;
    }

    IODebug("=== HW Accel Init FAILED ===");
    /* Non-fatal — kext still runs in framebuffer mode */
    return false;
}

/*
 * ─────────────────────────────────────────────────────────────────
 *  Static Callback Trampolines
 *
 *  These bridge C-style function pointers from MyIntelRingCallbacks
 *  to MyIntelGPU instance methods.
 * ─────────────────────────────────────────────────────────────────
 */

uint32_t MyIntelGPU::_readReg32(void *context, uint32_t offset) {
    MyIntelGPU *self = static_cast<MyIntelGPU *>(context);
    return self ? self->readReg32(offset) : 0xFFFFFFFF;
}

void MyIntelGPU::_writeReg32(void *context, uint32_t offset, uint32_t value) {
    MyIntelGPU *self = static_cast<MyIntelGPU *>(context);
    if (self)
        self->writeReg32(offset, value);
}

void *MyIntelGPU::_gemAlloc(void *context, uint32_t size, uint32_t flags) {
    MyIntelGPU *self = static_cast<MyIntelGPU *>(context);
    if (!self)
        return NULL;

    /* Cast to volatile-aware pointer for GEM buffer */
    return (void *)gemBufferCreate(size, flags, (uint32_t *)self->fGsm, self->fGttTotal, (void *)self->fApertureVA,
                                   self->fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, self);
}

void MyIntelGPU::_gemFree(void *context, void *buffer) {
    if (!buffer)
        return;

    MyIntelGPU *self = static_cast<MyIntelGPU *>(context);
    if (!self)
        return;

    gemBufferDestroy((MyIntelGEMBuffer *)buffer, (uint32_t *)self->fGsm, &MyIntelGPU::ggttInvalidateTrampoline, self);
}

uint32_t MyIntelGPU::_gemGetOffset(void *context, const void *buffer) {
    if (!buffer)
        return 0;

    const MyIntelGEMBuffer *gemBuf = (const MyIntelGEMBuffer *)buffer;
    return gemBuf->ggttOffset;
}

void *MyIntelGPU::_gemGetVAddr(void *context, const void *buffer) {
    if (!buffer)
        return NULL;

    const MyIntelGEMBuffer *gemBuf = (const MyIntelGEMBuffer *)buffer;
    return gemBuf->cpuAddr;
}

const uint64_t *MyIntelGPU::_gemGetPagesPhys(void *context, const void *buffer) {
    if (!buffer)
        return NULL;

    /* Per-page physical addresses (pagesPhys[]), resolved at buffer create —
     * IOMallocAligned does NOT guarantee physical contiguity, so the PPGTT
     * PTE map must use pagesPhys[i], never physAddr + i*PAGE. */
    const MyIntelGEMBuffer *gemBuf = (const MyIntelGEMBuffer *)buffer;
    return gemBuf->pagesPhys;
}

bool MyIntelGPU::_forceWakeGet(void *context) {
    MyIntelGPU *self = static_cast<MyIntelGPU *>(context);
    return self ? self->forceWakeGet() : false;
}

void MyIntelGPU::_forceWakePut(void *context) {
    MyIntelGPU *self = static_cast<MyIntelGPU *>(context);
    if (self)
        self->forceWakePut();
}

bool MyIntelGPU::_inIrqContext(void *context) {
    MyIntelGPU *self = static_cast<MyIntelGPU *>(context);
    return self ? self->fInIrqContext : false;
}

/* WB flush bridge for the ring layer: ring dwords, LRC state and PPGTT PTEs
 * must be in memory before the engine fetches them. */
void MyIntelGPU::_clflush(void *context, const void *addr, uintptr_t size) {
    MyIntelGPU *self = static_cast<MyIntelGPU *>(context);
    if (self)
        self->clflushRange(addr, size);
}

#pragma mark -
#pragma mark - Phase 6 — Power Management

/*
 * Phase 6 — Power Management for Raptor Lake (Gen12.2)
 *
 * Extracted from XE driver: xe_pm.c, xe_force_wake.c, xe_gt_idle.c
 *
 * Three-layer architecture:
 *   1. Force Wake — wake GT domain before register access during RC6
 *   2. RC6 (Render Standby) — deep GPU idle state for power saving
 *   3. Display Panel Power — eDP VDD/BL enable sequencing
 *
 * Suspend flow (xe_pm_suspend):
 *   1. Disable C6 idle → force GT awake
 *   2. Save engine state (rings)
 *   3. Panel power off
 *
 * Resume flow (xe_pm_resume):
 *   1. Force wake GT → disable C6
 *   2. Restore engine state
 *   3. Re-enable C6
 *   4. Panel power on
 */

/* Program the WOPCM partition once per boot. Both DMA loaders depend on it;
 * writing the same constants again is idempotent, but only the first call
 * needs to run. */
static void wopcmInitForADLP(MyIntelGPU *gpu) {
    if (gpu->isWopcmReady()) {
        return;
    }
    gpu->writeReg32(GUC_WOPCM_SIZE_REG, (WOPCM_GUC_SIZE_ADLP & GUC_WOPCM_SIZE_MASK) | GUC_WOPCM_SIZE_LOCKED);
    gpu->writeReg32(DMA_GUC_WOPCM_OFFSET_REG,
                    (WOPCM_GUC_BASE_ADLP & GUC_WOPCM_OFFSET_MASK) | HUC_LOADING_AGENT_GUC | GUC_WOPCM_OFFSET_VALID);
    uint32_t postWopcmSize = gpu->readReg32(GUC_WOPCM_SIZE_REG);
    uint32_t postWopcmOff = gpu->readReg32(DMA_GUC_WOPCM_OFFSET_REG);
    IODebug("WOPCM init SIZE=0x%X (locked=%u) OFFSET=0x%X (valid=%u)", postWopcmSize,
            (postWopcmSize & GUC_WOPCM_SIZE_LOCKED) ? 1u : 0u, postWopcmOff,
            (postWopcmOff & GUC_WOPCM_OFFSET_VALID) ? 1u : 0u);
    gpu->setWopcmReady();
}

static const uint32_t GUC_ADS_PAGE_SIZE = 0x1000;
static const uint32_t GUC_ADS_PRIVATE_SIZE_OFFSET = 0x78;
static const uint32_t GUC_ADS_PRIVATE_SIZE_LIMIT = 0x01000000; /* 16 MB cap (adlp_guc_70 needs 8 MB+4 KB, per the CSS header at 0x78) */
static const uint32_t GUC_BOOT_PARAM_SCRATCH_BASE = 0xC180;
static const uint32_t GUC_CTL_DISABLE_SCHEDULER = 1u << 14;
static const uint32_t GUC_LOG_DISABLED = 1u << 6;
static const uint32_t GUC_WA_TSC_CHECK_ON_RC6 = 1u << 22;
static const uint32_t GUC_WA_POLLCS = 1u << 18;         /* Wa_22012773006 gen11/gen12 < XeHP */
static const uint32_t GUC_WA_PRE_PARSER = 1u << 14;     /* Wa_22011802037 (engine reset needs it) */
static const uint32_t GUC_ADS_ADDR_MASK = 0x1FFFFE;
static const uint32_t GUC_CTL_PARAM_COUNT = 14;

struct GuCAdsRegState {
    uint32_t address;
    uint16_t count;
    uint16_t reserved;
} __attribute__((packed));

struct GuCAds {
    GuCAdsRegState regStateList[16][32];
    uint32_t reserved0;
    uint32_t schedulerPolicies;
    uint32_t gtSystemInfo;
    uint32_t reserved1;
    uint32_t controlData;
    uint32_t goldenContextLrca[16];
    uint32_t engineStateSize[16];
    uint32_t privateData;
    uint32_t reserved2;
    uint32_t captureInstance[2][16];
    uint32_t captureClass[2][16];
    uint32_t captureGlobal[2];
    uint32_t waKlvAddressLow;
    uint32_t waKlvAddressHigh;
    uint32_t waKlvSize;
    uint32_t reserved3[11];
} __attribute__((packed));

struct GuCAdsPolicies {
    uint32_t submissionQueueDepth[16];
    uint32_t dpcPromoteTime;
    uint32_t isValid;
    uint32_t maxNumWorkItems;
    uint32_t globalFlags;
    uint32_t reserved[4];
} __attribute__((packed));

struct GuCAdsGtSystemInfo {
    uint8_t mappingTable[16][32];
    uint32_t engineEnabledMasks[16];
    uint32_t genericInfo[16];
} __attribute__((packed));

struct GuCAdsEngineUsage {
    uint32_t data[16][32][8];
} __attribute__((packed));

struct GuCAdsStaticData {
    GuCAds ads;
    GuCAdsPolicies policies;
    GuCAdsGtSystemInfo systemInfo;
    GuCAdsEngineUsage engineUsage;
} __attribute__((packed));

static_assert(sizeof(GuCAds) == 4572, "GuC ADS ABI size");
static_assert(sizeof(GuCAdsPolicies) == 96, "GuC policies ABI size");
static_assert(sizeof(GuCAdsGtSystemInfo) == 640, "GuC system info ABI size");
static_assert(sizeof(GuCAdsEngineUsage) == 16384, "GuC engine usage ABI size");

static bool gucPrepareAds(MyIntelGPU *gpu, uint32_t fwGgttOffset, uint32_t fwSize, uint32_t *adsFlags) {
    if (!gpu || !adsFlags || fwSize < 0x7C)
        return false;
    uint32_t privateSize = gpu->readAperture32(fwGgttOffset + GUC_ADS_PRIVATE_SIZE_OFFSET);
    if (privateSize > GUC_ADS_PRIVATE_SIZE_LIMIT)
        return false;
    const uint32_t privateOffset = (sizeof(GuCAdsStaticData) + 0xFFF) & ~0xFFFu;
    const uint32_t privateAllocation = (privateSize + GUC_ADS_PAGE_SIZE - 1) & ~(GUC_ADS_PAGE_SIZE - 1);
    const uint32_t requiredSize = privateOffset + privateAllocation;

    MyIntelGEMBuffer *blob = gpu->getGucAdsBlob();
    if (!blob) {
        blob = gemBufferCreate(requiredSize,
                               GEM_FLAG_CPU_WRITE | GEM_FLAG_CPU_READ | GEM_FLAG_GPU_READ | GEM_FLAG_GPU_WRITE,
                               gpu->getGsm(), gpu->getGttTotal(), (void *)gpu->getApertureVA(), gpu->getApertureSize(),
                               &MyIntelGPU::ggttInvalidateTrampoline, gpu);
        if (!blob)
            return false;
        gpu->setGucAdsBlob(blob);
    }

    const uint32_t encodedAddress = blob->ggttOffset >> 11;
    if (!blob->cpuAddr || !blob->ggttOffset || (blob->ggttOffset & (GUC_ADS_PAGE_SIZE - 1)) ||
        blob->size < requiredSize || (encodedAddress & ~GUC_ADS_ADDR_MASK))
        return false;

    memset(blob->cpuAddr, 0, blob->size);
    GuCAdsStaticData *data = (GuCAdsStaticData *)blob->cpuAddr;
    data->ads.schedulerPolicies = blob->ggttOffset + offsetof(GuCAdsStaticData, policies);
    data->ads.gtSystemInfo = blob->ggttOffset + offsetof(GuCAdsStaticData, systemInfo);
    data->ads.privateData = blob->ggttOffset + privateOffset;
    /* Populate the engine table and masks exactly as i915 does — an empty
     * map makes the GuC uCode reject the init data (0x71
     * INIT_DATA_INVALID), which is the boot-time stall we saw. */
    #define GUC_RENDER_CLASS 0
    #define GUC_VIDEO_CLASS 1
    #define GUC_VIDEOENHANCE_CLASS 2
    #define GUC_BLITTER_CLASS 3
    /* Unused entries = GUC_MAX_INSTANCES_PER_CLASS (32), textbook
     * intel_guc_ads.c fill_engine_enable... mapping init. (Was 0xFF.) */
    memset(data->systemInfo.mappingTable, 32, sizeof(data->systemInfo.mappingTable));
    data->systemInfo.mappingTable[GUC_RENDER_CLASS][0] = 0;  /* RCS0 */
    /* mapping_table[guc_class][ilog2(logical_mask)] = physical instance
     * (intel_guc_ads.c guc_mapping_table_init): VCS2 is logical index 1 but
     * physical instance 2. Only enumerated engines get an entry (textbook
     * iterates for_each_engine). Media slots: 0=phys0, 1=phys2. */
    if (gpu->isVdboxEnumerated(0))
        data->systemInfo.mappingTable[GUC_VIDEO_CLASS][0] = 0; /* VCS0 phys0 */
    if (gpu->isVdboxEnumerated(1))
        data->systemInfo.mappingTable[GUC_VIDEO_CLASS][1] = 2; /* VCS2 phys2 */
    data->systemInfo.mappingTable[GUC_VIDEOENHANCE_CLASS][0] = 0; /* VEBOX0 */
    data->systemInfo.mappingTable[GUC_BLITTER_CLASS][0] = 0; /* BCS0 */
    data->systemInfo.engineEnabledMasks[GUC_RENDER_CLASS] = 1;    /* RCS0 */
    /* VDBOX_MASK(gt): physical bits of enumerated VDBOXes (5 = VCS0|VCS2) */
    data->systemInfo.engineEnabledMasks[GUC_VIDEO_CLASS] = gpu->getVdboxEnabledMask();
    data->systemInfo.engineEnabledMasks[GUC_VIDEOENHANCE_CLASS] = 1; /* VEBOX0 */
    data->systemInfo.engineEnabledMasks[GUC_BLITTER_CLASS] = 1;   /* BCS0 */
    data->systemInfo.genericInfo[0] = 1;       /* SLICE_ENABLED */
    /* VDBOX_SFC_SUPPORT_MASK = vdbox_sfc_access (gt/intel_guc_ads.c) */
    data->systemInfo.genericInfo[1] = gpu->getVdboxSfcAccessMask();
    {
        /* GEN12_DIST_DBS_POPULATED (0xD08): DOORBELL_COUNT_PER_SQIDI =
         * ((reg >> 16) & 0xFF) + 1 (intel_guc_ads.c). Was >>8 &0xF. */
        uint32_t dbs = gpu->readReg32(0xD08);
        data->systemInfo.genericInfo[2] = ((dbs >> 16) & 0xFFu) + 1;
    }
    data->policies.dpcPromoteTime = 500000;
    data->policies.isValid = 1;
    data->policies.maxNumWorkItems = 15;

    gpu->ggttInvalidate();
    gpu->clflushRange(blob->cpuAddr, blob->size);
    *adsFlags = encodedAddress;
    return true;
}

static void gucWriteControlParams(MyIntelGPU *gpu, uint32_t fwGgttOffset, uint32_t adsFlags) {
    uint32_t params[GUC_CTL_PARAM_COUNT] = {};
    uint32_t fwVersion = gpu->readAperture32(fwGgttOffset + 0x40);
    uint32_t major = (fwVersion >> 16) & 0xFF;
    uint32_t minor = (fwVersion >> 8) & 0xFF;
    /* WA flags (intel_guc.c guc_ctl_wa_flags): PRE_PARSER for ver>=11 &&
     * ver_full<12.70 (true on RPL-U 12.00 too); TSC only fw>=70.7. POLLCS is
     * ver_full<12.55 only — RPL-U/adl_p is 12.00, so set it below. */
    params[1] = GUC_WA_PRE_PARSER;
    if (gpu->getGraphicsVer() < 0xC5)
        params[1] |= GUC_WA_POLLCS;
    if (major > 70 || (major == 70 && minor >= 7))
        params[1] |= GUC_WA_TSC_CHECK_ON_RC6;
    params[2] = GUC_CTL_DISABLE_SCHEDULER;
    params[3] = GUC_LOG_DISABLED;
    params[4] = adsFlags;
    params[5] = (gpu->getDeviceID() << 16) | (gpu->getRevision() & 0xFF);

    gpu->writeReg32(GUC_BOOT_PARAM_SCRATCH_BASE, 0);
    for (uint32_t i = 0; i < GUC_CTL_PARAM_COUNT; i++)
        gpu->writeReg32(GUC_BOOT_PARAM_SCRATCH_BASE + (i + 1) * sizeof(uint32_t), params[i]);
}

/*
 * vcsLoadGuCFirmware — Load GuC firmware via WOPCM DMA engine
 *
 * Implements the i915 GuC load sequence (intel_guc_fw.c):
 *   guc_prepare_xfer()  → program GUC_SHIM_CONTROL (+ GUC_SHIM_CONTROL2 on IP 12.50+)
 *   guc_xfer_rsa()      → copy RSA signature into UOS_RSA_SCRATCH[0..63]
 *   intel_uc_fw_upload()→ DMA from GGTT to WOPCM dest 0x2000 with UOS_MOVE; the
 *                         source address is (vma.start + dma_start_offset)
 *   guc_wait_ucode()    → poll GUC_STATUS.GS_UKERNEL until READY (0xF0)
 *
 * GuC must be running before HuC can be authenticated on Gen12 (the GuC, not
 * the VCR, is the HuC loading agent there). The DMA_COPY_SIZE is derived from
 * the CSS header: 128 + (size_dw - header_size_dw) * 4.
 *
 * @param gpu      MyIntelGPU instance (register access + GGTT offset)
 * @param ggttOff  Source GGTT offset of the GuC image in aperture
 * @param fwSize   Raw file size in bytes (fallback if CSS parse fails)
 * @return true if GUC_STATUS reports GS_UKERNEL == READY, else false
 */
bool vcsLoadGuCFirmware(MyIntelGPU *gpu, uint32_t ggttOff, uint32_t fwSize) {
    if (!gpu) {
        IODebug("GuC Load: INVALID params (gpu=%p)", gpu);
        return false;
    }
    if (ggttOff == 0) {
        IODebug("GuC Load: FAILED — GGTT offset 0");
        return false;
    }
    if (!gpu->forceWakeGet()) {
        IODebug("GuC Load: FAILED — forceWakeGet");
        return false;
    }

    uint32_t headerDw = gpu->readAperture32(ggttOff + 0x04);
    uint32_t totalFwDw = gpu->readAperture32(ggttOff + 0x18);
    uint32_t copySize = fwSize;
    if (headerDw > 0 && totalFwDw > headerDw) {
        copySize = 128u + (totalFwDw - headerDw) * 4u;
    }

    bool success = false;
    do {
        /* uc_init_wopcm_regs(): lock WOPCM and publish the GuC base before the
         * firmware DMA. HuC DMA runs first and programs the same registers. */
        wopcmInitForADLP(gpu);

        uint32_t adsFlags = 0;
        if (!gucPrepareAds(gpu, ggttOff, fwSize, &adsFlags)) {
            IODebug("GuC Load: FAILED — ADS setup");
            break;
        }
        gucWriteControlParams(gpu, ggttOff, adsFlags);

        /* guc_prepare_xfer(): must run before the DMA. On IP < 12.55 (ADLP =
         * 12.50) i915 also sets SRAM_INIT_TO_ZEROES + MIA_CACHING; without
         * SRAM_INIT_TO_ZEROES the MCU stays in reset (GUC_STATUS=0x1). */
        uint32_t shimFlags = GUC_DISABLE_SRAM_INIT_TO_ZEROES | GUC_ENABLE_READ_CACHE_LOGIC | GUC_ENABLE_MIA_CACHING |
                             GUC_ENABLE_READ_CACHE_FOR_SRAM_DATA | GUC_ENABLE_READ_CACHE_FOR_WOPCM_DATA |
                             GUC_ENABLE_MIA_CLOCK_GATING;
        gpu->writeReg32(GUC_SHIM_CONTROL, shimFlags);
        gpu->writeReg32(GEN9_GT_PM_CONFIG, GT_DOORBELL_ENABLE);
        gpu->writeReg32(GUC_SHIM_CONTROL2, gpu->readReg32(GUC_SHIM_CONTROL2) | GUC_ENABLE_DEBUG_REG);

        /* guc_xfer_rsa(): copy RSA signature from firmware blob to UOS_RSA_SCRATCH.
         * The RSA is the 64 DW immediately after header+uCode in the CSS image.
         * Bounds-check like the HuC auth path: a truncated image must fail the
         * load here instead of copying whatever follows the buffer in GGTT. */
        if (copySize + 256 > fwSize) {
            IODebug("GuC Load: FAILED — RSA copySize=0x%X+256 beyond fwSize=0x%X", copySize, fwSize);
            break;
        }
        uint32_t rsaDwOff = ggttOff + copySize;
        for (uint32_t i = 0; i < UOS_RSA_SCRATCH_COUNT; i++) {
            gpu->writeReg32(UOS_RSA_SCRATCH(i), gpu->readAperture32(rsaDwOff + i * 4));
        }

        /* Destination: WOPCM offset 0x2000 (i915 intel_guc_fw_upload: "uCode
         * expects the code to be loaded at 8k; locations below are the stack"). */
        gpu->writeReg32(DMA_ADDR_0_LOW, ggttOff);
        gpu->writeReg32(DMA_ADDR_0_HIGH, 0);
        gpu->writeReg32(DMA_ADDR_1_LOW, 0x2000);
        gpu->writeReg32(DMA_ADDR_1_HIGH, DMA_ADDRESS_SPACE_WOPCM);
        gpu->writeReg32(DMA_COPY_SIZE, copySize);

        /* DMA_CTRL is a MASKED register on Gen12: bits 31:16 are the write-enable
         * mask for bits 15:0 (i915 REG_MASKED_FIELD_ENABLE = value | value<<16).
         * A plain write leaves the mask at 0, HW drops it, START_DMA never
         * asserts and the poll below reports a false "complete" (reads 0). */
        uint32_t dmaCtrl = UOS_MOVE | START_DMA;
        gpu->writeReg32(DMA_CTRL, (dmaCtrl << 16) | dmaCtrl);

        bool dmaDone = false;
        for (int i = 0; i < 100; i++) {
            IODelay(1000);
            uint32_t ctrl = gpu->readReg32(DMA_CTRL);
            if ((ctrl & START_DMA) == 0) {
                dmaDone = true;
                break;
            }
        }

        /* i915 uc_fw_xfer(): clear the write-enable bits once DMA is over */
        gpu->writeReg32(DMA_CTRL, UOS_MOVE << 16);

        if (!dmaDone) {
            IODebug("GuC Load: FAILED — DMA timeout (DMA_CTRL=0x%X)", gpu->readReg32(DMA_CTRL));
            break;
        }

        /* guc_wait_ucode(): poll for GS_UKERNEL == READY. The bootrom stage
         * (GS_BOOTROM) reports failure codes such as WOPCM_FAILED (0x74) /
         * LOADLOC_FAILED (0x75) / RSA_FAILED (0x50) when the IFWI did not
         * prepare the WOPCM or the signature is rejected. */
        uint32_t lastStatus = 0;
        for (int i = 0; i < 500; i++) {
            uint32_t status = gpu->readReg32(GUC_STATUS_REG);
            lastStatus = status;
            uint32_t ukernel = (status & GS_UKERNEL_MASK) >> GS_UKERNEL_SHIFT;
            uint32_t bootrom = (status & GS_BOOTROM_MASK) >> GS_BOOTROM_SHIFT;
            if (ukernel == GUC_LOAD_STATUS_READY) {
                success = true;
                IODebug("GuC Load: READY");
                break;
            }
            /* Any known bootrom failure — stop early instead of burning 500 ms. */
            if (bootrom == 0x13 || bootrom == 0x2B || bootrom == 0x50 || bootrom == 0x73 || bootrom == 0x74 ||
                bootrom == 0x75 || bootrom == 0x77 || bootrom == 0x79 || bootrom == 0x7A || bootrom == 0x7E) {
                IODebug("GuC Load: FAILED — bootrom=0x%02X status=0x%X", bootrom, status);
                break;
            }
            IODelay(1000);
        }
        if (!success) {
            uint32_t ukernel = (lastStatus & GS_UKERNEL_MASK) >> GS_UKERNEL_SHIFT;
            uint32_t bootrom = (lastStatus & GS_BOOTROM_MASK) >> GS_BOOTROM_SHIFT;
            IODebug("GuC Load: FAILED — timeout/never-ready status=0x%X ukernel=0x%02X bootrom=0x%02X", lastStatus,
                    ukernel, bootrom);
        }
    } while (false);

    gpu->forceWakePut();
    IODebug("GuC Load: %s", success ? "SUCCESS" : "FAILED");
    return success;
}

/*
 * vcsLoadHuCFirmware — Load HuC firmware via GuC WOPCM DMA engine
 *
 * Implements the Gen12 HuC firmware load sequence per i915:
 *   intel_huc_fw.c → intel_huc_fw_upload() → uc_fw_xfer()
 *
 * Sequence:
 *   1. Acquire FORCEWAKE (GT + RENDER) via forceWakeGet()
 *   2. Write source address (firmware GGTT offset) to DMA_ADDR_0_LOW/HIGH
 *   3. Write dest address (WOPCM offset 0) to DMA_ADDR_1_LOW/HIGH with
 *      DMA_ADDRESS_SPACE_WOPCM
 *   4. Write copy size (CSS header + uCode) to DMA_COPY_SIZE
 *   5. Start DMA with HUC_UKERNEL | START_DMA in DMA_CTRL
 *   6. Poll DMA_CTRL for START_DMA clear (timeout ~100ms)
 *   7. Release FORCEWAKE via forceWakePut()
 *   8. Verify HUC_LOAD_SUCCESSFUL in GEN11_HUC_KERNEL_LOAD_INFO
 *
 * @param gpu      MyIntelGPU instance (for register access)
 * @param ctx      VCS context (unused, for API compatibility)
 * @param fw       Pointer to firmware binary (CSS header + uCode) — unused, GGTT offset from gpu->fwGgttOffset
 * @param fwSize   Size of firmware binary in bytes
 * @return true on success, false on failure
 */
bool vcsLoadHuCFirmware(MyIntelGPU *gpu, void *ctx, const uint32_t *fw, uint32_t fwSize) {
    (void)fw;
    (void)ctx;
    (void)fwSize; /* fw/ctx unused; GGTT offset from gpu->fwGgttOffset */

    if (!gpu) {
        IODebug("HuC Load: INVALID params (gpu=%p)", gpu);
        return false;
    }

    /* Firmware GGTT offset must be pre-set by client via gpu->setFwGgttOffset() */
    if (gpu->getFwGgttOffset() == 0) {
        IODebug("HuC Load: FAILED — no firmware GGTT offset set (gpu->fwGgttOffset=0)");
        return false;
    }

    /* Acquire force wake for GT + RENDER domains */
    if (!gpu->forceWakeGet()) {
        IODebug("HuC Load: FAILED — forceWakeGet");
        return false;
    }
    /* WOPCM partition must exist before the DMA. HuC DMA runs BEFORE the GuC
     * boot (i915 "HuC must be loaded before GuC"): once GuC owns WOPCM the
     * CPU's HuC DMA is silently dropped. */
    wopcmInitForADLP(gpu);

    /* Pre-load engine state diagnostics (non-blocking). The VCR HuC load path
     * does not program GuC, so if the GuC/HuC block is unpowered these MMIO
     * reads return garbage (e.g. 0xFFFFC000) — which is why the HUC_LOAD oracle
     * is a false negative. Log once so the register sanity is observable. */
    {
        uint32_t gucStatus = gpu->readReg32(GUC_STATUS_REG);
        uint32_t wopcmSize = gpu->readReg32(GUC_WOPCM_SIZE_REG);
        uint32_t wopcmOff = gpu->readReg32(DMA_GUC_WOPCM_OFFSET_REG);
        uint32_t loadInfo0 = gpu->readReg32(GEN11_HUC_KERNEL_LOAD_INFO);
        uint32_t hucStatus2 = gpu->readReg32(HUC_STATUS2);
        IODebug("HuC Load: pre-diag GUC_STATUS=0x%X WOPCM_SIZE=0x%X WOPCM_OFF=0x%X loadInfo=0x%X status2=0x%X",
                gucStatus, wopcmSize, wopcmOff, loadInfo0, hucStatus2);
    }

    bool success = false;
    uint32_t fwGgttOffset = gpu->getFwGgttOffset();
    uint32_t fwSz = gpu->getFwSize();

    do {
        IODebug("HuC Load: fwGgttOffset=0x%X fwSize=%u", fwGgttOffset, fwSz);

        /*
         * Compute DMA copy size per i915 __check_ccs_header():
         *   ucode_size = (size_dw - header_size_dw) * 4
         *   copy_size  = sizeof(uc_css_header) + ucode_size = 128 + ucode_size
         * Field offsets are from i915 struct uc_css_header (intel_uc_fw_abi.h,
         * sizeof == 128): header_size_dw @ 0x04, size_dw @ 0x18.
         */
        uint32_t headerDw = gpu->readAperture32(fwGgttOffset + 0x04);
        uint32_t totalFwDw = gpu->readAperture32(fwGgttOffset + 0x18);
        uint32_t dmaCopySize = fwSz;
        if (headerDw > 0 && totalFwDw > headerDw) {
            dmaCopySize = 128u + (totalFwDw - headerDw) * 4u;
        }
        IODebug("HuC Load: CSS size_dw=%u header_size_dw=%u -> DMA_COPY_SIZE=%u (file=%u)", totalFwDw, headerDw,
                dmaCopySize, fwSz);

        /* Program DMA engine (GuC WOPCM DMA) per i915 uc_fw_xfer() */
        /* Source: firmware in GGTT */
        gpu->writeReg32(DMA_ADDR_0_LOW, fwGgttOffset);
        gpu->writeReg32(DMA_ADDR_0_HIGH, 0);

        /* Destination: WOPCM offset 0, space = WOPCM */
        gpu->writeReg32(DMA_ADDR_1_LOW, 0);
        gpu->writeReg32(DMA_ADDR_1_HIGH, DMA_ADDRESS_SPACE_WOPCM);

        /* Transfer size: CSS header (128B) + uCode (per i915) */
        gpu->writeReg32(DMA_COPY_SIZE, dmaCopySize);

        /* Start DMA: HUC_UKERNEL | START_DMA (bit 9 | bit 0). The HuC loading
         * agent is NOT a DMA_CTRL field — it lives in DMA_GUC_WOPCM_OFFSET.
         * DMA_CTRL is masked on Gen12: value in bits 15:0, write-enable in
         * bits 31:16 (i915 REG_MASKED_FIELD_ENABLE) — a plain write is dropped. */
        uint32_t hucCtrl = HUC_UKERNEL | START_DMA;
        gpu->writeReg32(DMA_CTRL, (hucCtrl << 16) | hucCtrl);
        IODebug("HuC Load: DMA_CTRL start=0x%X (masked write)", gpu->readReg32(DMA_CTRL));

        /* Poll for completion (i915 intel_wait_for_register_fw: 100ms timeout) */
        success = false;
        for (int i = 0; i < 100; i++) { /* 100 * 1ms = 100ms */
            IODelay(1000);
            uint32_t ctrl = gpu->readReg32(DMA_CTRL);
            if ((ctrl & START_DMA) == 0) {
                success = true;
                IODebug("HuC Load: DMA complete after %d ms (DMA_CTRL=0x%X)", i + 1, ctrl);
                break;
            }
        }

        /* i915 uc_fw_xfer(): clear the write-enable bits once DMA is over */
        gpu->writeReg32(DMA_CTRL, HUC_UKERNEL << 16);

        if (!success) {
            IODebug("HuC Load: FAILED — DMA timeout (DMA_CTRL=0x%X)", gpu->readReg32(DMA_CTRL));
            break;
        }

        /* HuC image is now in WOPCM. Authentication is a separate step done
         * via the GuC (vcsAuthenticateHuC, called after the GuC is READY) —
         * HUC_LOAD_SUCCESSFUL cannot be set before that. */
        success = true;

    } while (false);

    gpu->forceWakePut();

    if (success) {
        IODebug("HuC Load: SUCCESS");
    } else {
        IODebug("HuC Load: FAILED");
    }

    return success;
}

struct CtbBufferDesc {
    uint32_t head, tail, status, reserved[13];
};

/*
 * Gen12 GuC MMIO serialization: drain CPU writes, perform a posting read from
 * the last request register, then order that read before notifying the GuC.
 * This mirrors i915 intel_guc_send_mmio()'s posting read before notify.
 */
static void gucMmioSerializationBarrier(MyIntelGPU *gpu, uint32_t lastRequestReg) {
    OSSynchronizeIO();
    (void)gpu->readReg32(lastRequestReg);
    OSSynchronizeIO();
}

class GucMmioLockGuard {
  public:
    explicit GucMmioLockGuard(IOLock *lock) : fLock(lock) {
        if (fLock) {
            IOLockLock(fLock);
        }
    }

    ~GucMmioLockGuard() {
        if (fLock) {
            IOLockUnlock(fLock);
        }
    }

    bool isLocked() const { return fLock != NULL; }

  private:
    IOLock *fLock;
};

/* MMIO round-trip on the HXG channel, including GuC BUSY and RETRY responses. */
static bool gucMmioExchange(MyIntelGPU *gpu, const uint32_t *request, uint32_t len, uint32_t *outHeader) {
    if (len == 0 || len > 4) {
        return false;
    }
    GucMmioLockGuard lock(gpu ? gpu->getGucMmioLock() : NULL);
    if (!lock.isLocked()) {
        IODebug("GuC MMIO: transaction lock unavailable");
        return false;
    }
    uint32_t header = 0;
    /* i915 serializes sends and resends RETRY responses. */
    for (uint32_t attempt = 0; attempt < 1000; attempt++) {
        for (uint32_t i = 0; i < len; i++) {
            gpu->writeReg32(GEN11_SOFT_SCRATCH(i), request[i]);
        }
        gucMmioSerializationBarrier(gpu, GEN11_SOFT_SCRATCH(len - 1));
        gpu->writeReg32(GEN11_GUC_HOST_INTERRUPT, GUC_SEND_TRIGGER);

        bool replied = false;
        for (uint32_t i = 0; i < 1000; i++) {
            IODelay(10);
            header = gpu->readReg32(GEN11_SOFT_SCRATCH(0));
            if (header & GUC_HXG_MSG_0_ORIGIN) {
                replied = true;
                break;
            }
        }
        if (!replied) {
            if (outHeader) {
                *outHeader = header;
            }
            IODebug("GuC MMIO: no reply action=0x%x", request[0]);
            return false;
        }

        uint32_t type = header & GUC_HXG_MSG_0_TYPE;
        if (type == GUC_HXG_TYPE_NO_RESPONSE_BUSY) {
            bool completed = false;
            /* i915 waits up to one second for GuC to leave BUSY. */
            for (uint32_t i = 0; i < 10000; i++) {
                IODelay(100);
                header = gpu->readReg32(GEN11_SOFT_SCRATCH(0));
                if (!(header & GUC_HXG_MSG_0_ORIGIN) ||
                    (header & GUC_HXG_MSG_0_TYPE) != GUC_HXG_TYPE_NO_RESPONSE_BUSY) {
                    completed = true;
                    break;
                }
            }
            if (!completed || !(header & GUC_HXG_MSG_0_ORIGIN)) {
                if (outHeader) {
                    *outHeader = header;
                }
                IODebug("GuC MMIO: busy timeout action=0x%x header=0x%x", request[0], header);
                return false;
            }
            type = header & GUC_HXG_MSG_0_TYPE;
        }

        if (type == GUC_HXG_TYPE_NO_RESPONSE_RETRY) {
            if (attempt == 0 || (attempt + 1) % 100 == 0) {
                IODebug("GuC MMIO: retry action=0x%x reason=%u count=%u", request[0],
                        header & 0x0FFFFFFFu, attempt + 1);
            }
            continue;
        }

        if (outHeader) {
            *outHeader = header;
        }
        return true;
    }

    if (outHeader) {
        *outHeader = header;
    }
    IODebug("GuC MMIO: retry limit action=0x%x count=1000 last=0x%x reason=%u", request[0], header,
            header & 0x0FFFFFFFu);
    return false;
}

/* HOST2GUC_SELF_CFG: set one KLV (descriptor/addr/size) for a CT buffer. */
static bool gucSelfCfg(MyIntelGPU *gpu, uint16_t key, uint32_t len, uint64_t value) {
    uint32_t req[4] = {
        INTEL_GUC_ACTION_HOST2GUC_SELF_CFG,
        ((uint32_t)key << 16) | (len & 0xFFFFu),
        (uint32_t)(value & 0xFFFFFFFFu),
        (uint32_t)(value >> 32),
    };
    uint32_t header = 0;
    if (!gucMmioExchange(gpu, req, 4, &header)) {
        IODebug("GuC self_cfg: exchange failed key=0x%x lastHeader=0x%x", key, header);
        return false;
    }
    if ((header & GUC_HXG_MSG_0_TYPE) == GUC_HXG_TYPE_RESPONSE_SUCCESS &&
        (header & 0x0FFFFFFFu) == 1u) {
        return true;
    }

    uint32_t t1 = gpu->readReg32(GEN11_SOFT_SCRATCH(1));
    uint32_t t2 = gpu->readReg32(GEN11_SOFT_SCRATCH(2));
    uint32_t t3 = gpu->readReg32(GEN11_SOFT_SCRATCH(3));
    IODebug("GuC self_cfg: failure key=0x%x header=0x%x t1=0x%x t2=0x%x t3=0x%x", key, header, t1, t2, t3);
    return false;
}

/*
 * vcsEnableGuCCommunication — allocate the CTB blob, register it with the GuC
 * (G2H first, then H2G), then enable CTB transport.
 *
 * Mirrors i915 intel_guc_ct_init + intel_guc_ct_enable: the GuC learns the
 * buffer locations through Self-Config KLVs over MMIO, never via direct
 * registers. Layout (one GEM allocation):
 *   [0, 2048)    send desc     [2048, 4096) recv desc
 *   [4096, 8192) H2G cmds      [8192, 24576) G2H cmds
 */
static bool vcsEnableGuCCommunication(MyIntelGPU *gpu) {
    if (gpu->getCtbBlob()) {
        return true; /* enable once per boot */
    }

    MyIntelGEMBuffer *blob =
        gemBufferCreate(CTB_BLOB_SIZE, GEM_FLAG_CPU_WRITE | GEM_FLAG_CPU_READ | GEM_FLAG_GPU_READ | GEM_FLAG_GPU_WRITE,
                        (uint32_t *)gpu->getGsm(), gpu->getGttTotal(), (void *)gpu->getApertureVA(),
                        gpu->getApertureSize(), &MyIntelGPU::ggttInvalidateTrampoline, gpu);
    if (!blob) {
        IODebug("GuC CTB: GEM alloc failed (%u bytes)", (uint32_t)CTB_BLOB_SIZE);
        return false;
    }
    memset(blob->cpuAddr, 0, CTB_BLOB_SIZE);
    gpu->ggttInvalidate();
    gpu->clflushRange(blob->cpuAddr, CTB_BLOB_SIZE);

    uint32_t base = blob->ggttOffset;
    uint32_t sendDesc = base;                         /* +0 */
    uint32_t recvDesc = base + CTB_DESC_SIZE;         /* +2048 */
    uint32_t h2gCmds = base + 2 * CTB_DESC_SIZE;      /* +4096 */
    uint32_t g2hCmds = h2gCmds + CTB_H2G_BUFFER_SIZE; /* +8192 */

    /* CTB address KLVs are 64-bit; size KLVs below remain 32-bit. */
    uint64_t vRdesc = recvDesc, vG2h = g2hCmds, vSendd = sendDesc, vH2g = h2gCmds;
    if (!gucSelfCfg(gpu, GUC_KLV_SELF_CFG_G2H_CTB_DESCRIPTOR_ADDR_KEY, 2, vRdesc) ||
        !gucSelfCfg(gpu, GUC_KLV_SELF_CFG_G2H_CTB_ADDR_KEY, 2, vG2h) ||
        !gucSelfCfg(gpu, GUC_KLV_SELF_CFG_G2H_CTB_SIZE_KEY, 1, CTB_G2H_BUFFER_SIZE) ||
        !gucSelfCfg(gpu, GUC_KLV_SELF_CFG_H2G_CTB_DESCRIPTOR_ADDR_KEY, 2, vSendd) ||
        !gucSelfCfg(gpu, GUC_KLV_SELF_CFG_H2G_CTB_ADDR_KEY, 2, vH2g) ||
        !gucSelfCfg(gpu, GUC_KLV_SELF_CFG_H2G_CTB_SIZE_KEY, 1, CTB_H2G_BUFFER_SIZE)) {
        IODebug("GuC CTB: buffer registration failed");
        return false;
    }

    uint32_t req[2] = {INTEL_GUC_ACTION_HOST2GUC_CONTROL_CTB, GUC_CTB_CONTROL_ENABLE};
    uint32_t header = 0;
    if (!gucMmioExchange(gpu, req, 2, &header)) {
        IODebug("GuC CTB: CONTROL_CTB no reply");
        return false;
    }
    if ((header & GUC_HXG_MSG_0_TYPE) != GUC_HXG_TYPE_RESPONSE_SUCCESS) {
        IODebug("GuC CTB: CONTROL_CTB refused header=0x%x", header);
        return false;
    }

    gpu->setCtbBlob(blob);
    IODebug("GuC CTB: enabled (blob ggtt=0x%X h2g=0x%X g2h=0x%X)", base, h2gCmds, g2hCmds);
    return true;
}

/*
 * vcsAuthenticateHuC — ask the GuC to authenticate the HuC image
 *
 * The HuC RSA signature sits at the tail of the firmware blob (header + uCode,
 * then RSA); the GuC authenticates it via INTEL_GUC_ACTION_AUTHENTICATE_HUC
 * carried by the CTB (the GuC does not accept this action over MMIO — it
 * answers RETRY_UNSPECIFIED). Steps: enable CTB transport, enqueue the message
 * (HXG header + RSA GGTT offset), ring GUC_HOST_INTERRUPT, then poll
 * HUC_LOAD_SUCCESSFUL (GEN11_HUC_KERNEL_LOAD_INFO bit0) or HUC_FW_VERIFIED
 * (HUC_STATUS2 bit7). HuC image must be in WOPCM (vcsLoadHuCFirmware) and GuC
 * READY.
 */
bool vcsAuthenticateHuC(MyIntelGPU *gpu) {
    if (!gpu) {
        return false;
    }
    uint32_t fwGgttOffset = gpu->getFwGgttOffset();
    uint32_t fwSz = gpu->getFwSize();
    if (fwGgttOffset == 0 || fwSz == 0) {
        IODebug("HuC Auth: no firmware set");
        return false;
    }

    /* RSA offset = fwGgttOffset + upload_size; upload_size = fwSz - rsa_size.
     * CSS 0x1C = key_size_dw (uc_css_header). */
    uint32_t keySizeDw = gpu->readAperture32(fwGgttOffset + 0x1C);
    if (keySizeDw == 0 || keySizeDw > 4096) {
        IODebug("HuC Auth: bad CSS key_size_dw=%u", keySizeDw);
        return false;
    }
    uint32_t rsaBytes = keySizeDw * 4;
    if (rsaBytes > fwSz) {
        IODebug("HuC Auth: CSS key size %u > fw size %u", rsaBytes, fwSz);
        return false;
    }
    /* RSA source = dma_start + 128 + ucode_size (intel_uc_fw.c), NOT
     * end-of-file. ucode_size from CSS header (0x04 header_dw, 0x18
     * total_dw) — same copySize math as the GuC DMA load. */
    uint32_t headerDw = gpu->readAperture32(fwGgttOffset + 0x04);
    uint32_t totalDw = gpu->readAperture32(fwGgttOffset + 0x18);
    uint32_t copySize = fwSz - rsaBytes;
    if (headerDw > 0 && totalDw > headerDw)
        copySize = 128u + (totalDw - headerDw) * 4u;
    uint32_t rsaGgtt = fwGgttOffset + copySize;
    if (rsaGgtt + rsaBytes > fwGgttOffset + fwSz) {
        IODebug("HuC Auth: RSA at 0x%X+%uB beyond fw size %u", rsaGgtt, rsaBytes, fwSz);
        return false;
    }
    IODebug("HuC Auth: rsaGgtt=0x%X (fw=0x%X size=%u rsa=%uB)", rsaGgtt, fwGgttOffset, fwSz, rsaBytes);

    if (!gpu->forceWakeGet()) {
        IODebug("HuC Auth: forceWakeGet failed");
        return false;
    }

    bool ok = false;
    do {
        if (!vcsEnableGuCCommunication(gpu)) {
            IODebug("HuC Auth: CTB enable failed");
            break;
        }

        uint8_t *cpu = (uint8_t *)gpu->getCtbBlob()->cpuAddr;
        struct CtbBufferDesc *sdesc = (struct CtbBufferDesc *)cpu;
        struct CtbBufferDesc *rdesc = (struct CtbBufferDesc *)(cpu + CTB_DESC_SIZE);
        volatile uint32_t *cmds = (volatile uint32_t *)(cpu + 2 * CTB_DESC_SIZE);
        const uint32_t size = CTB_H2G_DWORDS;

        uint32_t tail = sdesc->tail;
        if (tail >= size) {
            IODebug("HuC Auth: bad send desc tail=%u", tail);
            break;
        }

        /* Header: FENCE=1, FORMAT=HXG(0), NUM_DWORDS=2 (HXG + rsaGgtt) */
        uint32_t header = (1u << 16) | 2u;
        uint32_t i = tail;
        cmds[i] = header;
        i = (i + 1) % size;
        cmds[i] = INTEL_GUC_ACTION_AUTHENTICATE_HUC;
        i = (i + 1) % size;
        cmds[i] = rsaGgtt;
        uint32_t newTail = (i + 1) % size;
        OSSynchronizeIO();

        gpu->clflushRange((void *)cmds, CTB_H2G_BUFFER_SIZE);
        sdesc->tail = newTail;
        gpu->clflushRange(sdesc, sizeof(*sdesc));
        gpu->writeReg32(GEN11_GUC_HOST_INTERRUPT, GUC_SEND_TRIGGER);

        /* Auth proof on Gen12 is GEN11_HUC_KERNEL_LOAD_INFO bit0 only.
         * HUC_STATUS2 (0xD3B0) is pre-Gen11 — accepting it could report a
         * false VERIFIED, so it is no longer consulted. */
        for (int p = 0; p < 1000; p++) { /* 1000 * 1ms = 1 s */
            uint32_t loadInfo = gpu->readReg32(GEN11_HUC_KERNEL_LOAD_INFO);
            if (loadInfo & HUC_LOAD_SUCCESSFUL) {
                IODebug("HuC Auth: VERIFIED (loadInfo=0x%X)", loadInfo);
                ok = true;
                break;
            }
            IODelay(1000);
        }

        /* Parse + drain G2H response(s) by message length (not blind
         * head=tail): log type/fence header so GuC auth errors surface. */
        {
            volatile uint32_t *recvCmds =
                (volatile uint32_t *)(cpu + 2 * CTB_DESC_SIZE + CTB_H2G_BUFFER_SIZE);
            const uint32_t g2hDwords = CTB_G2H_BUFFER_SIZE / 4;
            while (rdesc->head != rdesc->tail) {
                /* CTB header dword0: NUM_DWORDS bits7:0 (+1 = total len,
                 * GUC_CTB_MSG_MIN_LEN). HXG header is dword1: TYPE bits30:28,
                 * DATA0 bits27:16 (guc_messages_abi.h) — decoding type/fence
                 * from dword0 was garbage; log-only fix, drain len unchanged. */
                uint32_t hdr = recvCmds[rdesc->head % g2hDwords];
                uint32_t hxg = recvCmds[(rdesc->head + 1) % g2hDwords];
                uint32_t type = (hxg >> 28) & 0x7u;
                uint32_t len = (hdr & 0xFFu) + 1;
                IODebug("HuC Auth: G2H hdr=0x%08X hxg=0x%08X type=%u data0=%u len=%u", hdr, hxg, type,
                        (hxg >> 16) & 0xFFFu, len);
                if (len == 0 || len > g2hDwords)
                    break;
                rdesc->head = (rdesc->head + len) % g2hDwords;
            }
            OSSynchronizeIO();
            gpu->clflushRange(rdesc, sizeof(*rdesc));
        }

        if (!ok) {
            uint32_t loadInfo = gpu->readReg32(GEN11_HUC_KERNEL_LOAD_INFO);
            IODebug("HuC Auth: FAILED — not verified (loadInfo=0x%X, g2h head=%u tail=%u status=0x%X)",
                    loadInfo, rdesc->head, rdesc->tail, rdesc->status);
        }
    } while (false);

    gpu->forceWakePut();
    IODebug("HuC Auth: %s", ok ? "SUCCESS" : "FAILED");
    return ok;
}

bool MyIntelGPU::forceWakeGet(void) {
    if (!fRegs || !isValidRegs())
        return false;

    /* 2.0.229 (ปฏิบัติการแหกตำรา, CRITICAL #2): IRQ-path fast path — the
     * engine that raised USER IRQ just executed commands, so it is awake by
     * definition. i915 gen11_gt_irq_handler() never calls forcewake; poll
     * the ACK once (no retry rounds, no 1ms inter-round delay) and defer on
     * timeout — the ALIVE ticker retries the pending kick (proven 2.0.228
     * pattern: "SKIP — retry pending"). */
    if (fInIrqContext || ml_at_interrupt_context()) {
        uint32_t ackGt = readReg32(FORCEWAKE_ACK_GT);
        uint32_t ackRender = readReg32(FORCEWAKE_ACK_RENDER);
        if ((ackGt & FW_BIT) && (ackRender & FW_BIT)) {
            /* 5.0.421: hold a real ref so the paired Put (e.g.
             * ringSubmitExeclists) decrements OUR ref, not someone
             * else's — IRQ steal-ref fix. Atomic only, no lock/sleep. */
            if (fStopping && fFWRefCount == 0)
                return false;
            OSIncrementAtomic(&fFWRefCount);
            return true;
        }
        IODebug("ForceWake: IRQ-path not awake (gt=0x%08X render=0x%08X) — deferring submit", ackGt, ackRender);
        return false;
    }

    /* 5.0.421: serialized wake transition. fFWLock is held across the ACK
     * poll below so a second normal thread blocks until the chip is truly
     * awake; the refcount is incremented ONLY on confirmed ACK (the old
     * increment-before-poll leaked +1 on every timeout and then handed
     * out fake-success true to later callers). During stop(), refuse to
     * START a new wake campaign when no ref is held — but an already-held
     * ref (e.g. the accel pin, released last in stop()) still fast-paths. */
    if (fFWLock)
        IOLockLock(fFWLock);
    if (fStopping && fFWRefCount == 0) {
        if (fFWLock)
            IOLockUnlock(fFWLock);
        return false;
    }
    if (fFWRefCount > 0) {
        OSIncrementAtomic(&fFWRefCount);
        if (fFWLock)
            IOLockUnlock(fFWLock);
        return true;
    }
    if (fFWRefCount == 0) {
        /*
         * Wake the two forcewake domains that exist on Gen11+ (i915
         * intel_uncore_fw_domains_init): GT + RENDER.
         *
         * There is NO single MEDIA domain on Gen11+ — FORCEWAKE_MEDIA_GEN9
         * (0xA270 / ACK 0xD88) is Gen9/10-only; Gen11+ media engines use
         * per-VDBOX/VEBOX domains (0xA540+4i / ACK 0xD50+4i). Waking the
         * phantom 0xA270 and polling 0xD88 made the MEDIA ack read 0
         * forever → 50ms timeout → HW accel disabled (boot log 2.0.8:
         * "ForceWake: TIMEOUT ... media=0x00000000" while gt/render were
         * already 0x1 = awake).
         *
         * RCS ring registers (RCS0_BASE = 0x2000) sit in the RENDER domain
         * (i915 __gen12_fw_ranges: 0x2000-0x26ff → FORCEWAKE_RENDER).
         * Mirrors i915 fw_domains_get() + wait_ack_set (FORCEWAKE_KERNEL
         * bit 0): if the domain is already awake (ack bit 0 set — e.g.
         * BIOS/GOP held wake), pass immediately.
         *
         * Write protocol (i915 fw_set): _MASKED_BIT_ENABLE(FORCEWAKE_KERNEL)
         * = value(bit0) | mask(bit16) — same multicast form the kext used.
         */
        /* Hard retry pool (2.0.215): i915 WaRsForcewakeAddDelayForAck treats
         * a single ACK timeout as non-fatal, but a fake success here made
         * ringSubmitExeclists write ELSP while the RENDER well was still
         * asleep → write dropped → desc readback 0x0, HEAD/CSB frozen, ring
         * commands pile up (E2 evidence: display mode hung boot). Retry the
         * wake request up to FW_RETRY_MAX rounds; return true ONLY on a
         * confirmed ACK, otherwise fail so the caller aborts instead of
         * programming a sleeping engine. */
        for (int attempt = 0; attempt < FW_RETRY_MAX; attempt++) {
            writeReg32(FORCEWAKE_GT, FW_BIT | FW_MASK);
            writeReg32(FORCEWAKE_RENDER, FW_BIT | FW_MASK);

            /* Wait for ACK — poll GT + RENDER (i915 __wait_for_ack, 50ms) */
            for (int i = 0; i < FW_ACK_TIMEOUT_US / 10; i++) {
                uint32_t ackGt = readReg32(FORCEWAKE_ACK_GT);
                uint32_t ackRender = readReg32(FORCEWAKE_ACK_RENDER);
                if ((ackGt & FW_BIT) && (ackRender & FW_BIT)) {
                    IODebug("ForceWake: domains awake (attempt %d: gt=0x%08X render=0x%08X)", attempt + 1, ackGt,
                            ackRender);
                    OSIncrementAtomic(&fFWRefCount); /* only now is the chip awake */
                    mediaForceWakeGet();
                    if (fFWLock)
                        IOLockUnlock(fFWLock);
                    return true;
                }
                IODelay(10); /* 10us per iteration */
            }
            IODelay(1000); /* 1ms between rounds (WaRsForcewakeAddDelayForAck) */
        }

        IODebug("ForceWake: ERROR — ACK timeout after %d attempts "
                "(gt=0x%08X render=0x%08X); refusing fake success — engine "
                "regs would be dropped",
                FW_RETRY_MAX, readReg32(FORCEWAKE_ACK_GT), readReg32(FORCEWAKE_ACK_RENDER));
        if (fFWLock)
            IOLockUnlock(fFWLock);
        return false; /* no ref taken on this path — nothing to release */
    }

    /* ref became >0 via the IRQ fast path while we waited on fFWLock:
     * take our own ref (still under lock) instead of borrowing theirs. */
    OSIncrementAtomic(&fFWRefCount);
    if (fFWLock)
        IOLockUnlock(fFWLock);
    return true;
}

/* Decrement only if positive; returns the new value, or -1 when the
 * count was already 0 (transient -1 is restored so racing Put callers
 * converge instead of driving the count negative). */
static int32_t fwRefDecIfPositive(volatile int32_t *ref) {
    int32_t v = OSDecrementAtomic(ref);
    if (v < 0) {
        OSIncrementAtomic(ref);
        return -1;
    }
    return v;
}

void MyIntelGPU::forceWakePut(void) {
    if (!fRegs || !isValidRegs())
        return;
    if (fFWRefCount == 0)
        return;

    /* 5.0.421: NEVER take the sleepable fFWLock in interrupt context
     * (IOLockLock there = kernel panic). The IRQ-filter kick path
     * (ring submit) and any hard-IRQ entry land here: atomic decrement
     * + MMIO release writes only. */
    if (fInIrqContext || ml_at_interrupt_context()) {
        if (fwRefDecIfPositive(&fFWRefCount) == 0) {
            writeReg32(FORCEWAKE_GT, FW_MASK);
            writeReg32(FORCEWAKE_RENDER, FW_MASK);
            mediaForceWakePut();
            /* A racing Get may have taken a fresh ref while the release
             * writes landed — re-assert wake bits so its MMIO is not
             * dropped by a power-down we just requested. */
            if (fFWRefCount > 0) {
                writeReg32(FORCEWAKE_GT, FW_BIT | FW_MASK);
                writeReg32(FORCEWAKE_RENDER, FW_BIT | FW_MASK);
            }
        }
        return;
    }
    if (fFWLock)
        IOLockLock(fFWLock);
    if (fwRefDecIfPositive(&fFWRefCount) == 0) {
        /* Release force wake — clear request bits on GT + RENDER */
        writeReg32(FORCEWAKE_GT, FW_MASK);
        writeReg32(FORCEWAKE_RENDER, FW_MASK);
        mediaForceWakePut();
        if (fFWRefCount > 0) {
            /* An IRQ-side Get raced the release and holds a live ref:
             * re-assert wake so the chip does not sleep under it. */
            writeReg32(FORCEWAKE_GT, FW_BIT | FW_MASK);
            writeReg32(FORCEWAKE_RENDER, FW_BIT | FW_MASK);
            mediaForceWakeGet();
        }
    }
    if (fFWLock)
        IOLockUnlock(fFWLock);
}

bool MyIntelGPU::mediaForceWakeAssert(uint32_t vdboxInstance, bool vebox, uint32_t timeoutUs) {
    if (!fRegs || !isValidRegs())
        return false;
    if (fMediaFWMissCount >= 3)
        return false;

    uint32_t setReg = vebox ? FORCEWAKE_MEDIA_VEBOX(0) : FORCEWAKE_MEDIA_VDBOX(vdboxInstance);
    uint32_t ackReg = vebox ? FORCEWAKE_ACK_MEDIA_VEBOX(0) : FORCEWAKE_ACK_MEDIA_VDBOX(vdboxInstance);
    const char *name = vebox ? "VEBOX0" : (vdboxInstance == 2 ? "VDBOX2" : "VDBOX0");

    writeReg32(setReg, FW_BIT | FW_MASK);

    uint32_t ack = 0;
    bool awake = false;
    for (uint32_t waited = 0; waited < timeoutUs; waited += 10) {
        ack = readReg32(ackReg);
        if (ack & FW_BIT) {
            awake = true;
            break;
        }
        IODelay(10);
    }

    IODebug("MediaForceWake: %s setReg=0x%05X ackReg=0x%05X set=0x%08X ack=0x%08X %s", name, setReg, ackReg,
            readReg32(setReg), ack, awake ? "AWAKE" : "TIMEOUT");
    return awake;
}

/*
 * Best-effort: a media ACK timeout must never fail the render path, so this
 * never returns a status and stops retrying after three consecutive misses.
 */
void MyIntelGPU::mediaForceWakeGet(void) {
    if (fMediaFWHeld || fMediaFWMissCount >= 3)
        return;

    bool vdbox0 = mediaForceWakeAssert(0, false, FW_MEDIA_ACK_TIMEOUT_US);
    bool vdbox2 = mediaForceWakeAssert(2, false, FW_MEDIA_ACK_TIMEOUT_US);
    bool vebox0 = mediaForceWakeAssert(0, true, FW_MEDIA_ACK_TIMEOUT_US);

    fMediaFWHeld = vdbox0 || vdbox2 || vebox0;
    if (fMediaFWHeld) {
        fMediaFWMissCount = 0;
        return;
    }
    if (++fMediaFWMissCount >= 3) {
        IODebug("MediaForceWake: no media domain ACKed 3x — media MMIO (0x1C0000-0x1D3FFF) reads 0; giving up");
    }
}

void MyIntelGPU::mediaForceWakePut(void) {
    if (!fMediaFWHeld)
        return;

    writeReg32(FORCEWAKE_MEDIA_VDBOX(0), FW_MASK);
    writeReg32(FORCEWAKE_MEDIA_VDBOX(2), FW_MASK);
    writeReg32(FORCEWAKE_MEDIA_VEBOX(0), FW_MASK);
    fMediaFWHeld = false;
}

bool MyIntelGPU::rc6Enable(void) {
    if (!fRegs || !isValidRegs())
        return false;
    if (!forceWakeGet())
        return false;

    /* Gen11+ RC6 thresholds — gt/intel_rc6.c gen11_rc6_enable()
     * (non-GuC-RC branch; our GuC never owns RC, submission is direct
     * execlists, so the host programs the full threshold set). */
    writeReg32(GEN6_RC6_WAKE_RATE_LIMIT, (54u << 16) | 85u);
    writeReg32(GEN10_MEDIA_WAKE_RATE_LIMIT, 150);
    writeReg32(GEN6_RC_EVALUATION_INTERVAL, 125000);
    writeReg32(RC_IDLE_HYSTERSIS, RC_IDLE_HYST_VALUE); /* 25 * 1280ns */
    {
        const uint32_t idleBases[] = {RCS0_BASE_REAL, BCS0_BASE_REAL, VCS0_BASE_REAL, VCS2_BASE_REAL, VECS0_BASE_REAL};
        for (uint32_t b = 0; b < sizeof(idleBases) / sizeof(idleBases[0]); b++)
            writeReg32(idleBases[b] + 0x54u, 10); /* RING_MAX_IDLE(base) */
    }
    writeReg32(GUC_MAX_IDLE_COUNT, 0xA);
    writeReg32(GEN6_RC_SLEEP, 0);
    writeReg32(GEN6_RC6_THRESHOLD, 50000);
    writeReg32(GEN9_MEDIA_PG_IDLE_HYSTERESIS, 60);
    writeReg32(GEN9_RENDER_PG_IDLE_HYSTERESIS, 60);

    /* Coarse PG policies (gen11_rc6_enable pg_enable set for ver >= 12):
     * RENDER | MEDIA | MEDIA_SAMPLER | VDN HCP+MFX for VCS0 and VCS2. */
    writeReg32(GEN9_PG_ENABLE,
               GEN9_RENDER_PG_ENABLE | GEN9_MEDIA_PG_ENABLE | GEN11_MEDIA_SAMPLER_PG_ENABLE |
                   VDN_HCP_POWERGATE_ENABLE(0) | VDN_MFX_POWERGATE_ENABLE(0) |
                   VDN_HCP_POWERGATE_ENABLE(2) | VDN_MFX_POWERGATE_ENABLE(2));

    /* Enable RC6: HW_ENABLE | RC6_ENABLE | EI_MODE(1) (gen11 ctl_enable) */
    writeReg32(RC_CONTROL, RC_CTL_HW_ENABLE | RC_CTL_RC6_ENABLE | RC_CTL_EI_MODE(1));

    /* Verify */
    uint32_t rcCtl = readReg32(RC_CONTROL);
    fRC6Enabled = (rcCtl & RC_CTL_RC6_ENABLE) != 0;

    forceWakePut();

    IODebug("RC6: %s (RC_CONTROL=0x%08X)", fRC6Enabled ? "enabled" : "FAILED", rcCtl);
    return fRC6Enabled;
}

void MyIntelGPU::rc6Disable(void) {
    if (!fRegs || !isValidRegs())
        return;
    if (!forceWakeGet())
        return;

    /* Disable RC6: clear both registers
     * (xe_gt_idle.c xe_gt_idle_disable_c6) */
    writeReg32(RC_CONTROL, 0);
    writeReg32(RC_STATE, 0);

    fRC6Enabled = false;

    forceWakePut();

    IODebug("RC6: disabled");
}

bool MyIntelGPU::gpuSuspend(void) {
    IODebug("=== GPU Suspend ===");
    mygpuProgress("suspend:enter");

    if (!fRegs || !isValidRegs()) {
        IODebug("GPU Suspend: SKIP — MMIO not available");
        return true;
    }

    /* Step 1: Disable RC6 → force GT awake
     * (xe_pm_suspend → xe_gt_idle_disable_c6) */
    rc6Disable();

    /* Step 2: Save ring tail registers (shadow state)
     * GPU may be in RC6 — rings must be stopped first */
    if (fRingRCS) {
        IODebug("Suspend: RCS ring saved (tail=%u)", ringGetTail(fRingRCS));
    }
    if (fRingBCS) {
        IODebug("Suspend: BCS ring saved (tail=%u)", ringGetTail(fRingBCS));
    }

    /* Step 3: Panel power off (intel_pps down sequence): unlock +
     * clear PANEL_POWER_ON (bit0) at the PCH PPS base. (The old code
     * cleared bit31 at the north 0x61204 = VIDEO_DIP_GCP_B.) */
    /* intel_pps_off_unlocked: clear PANEL_POWER_ON | PANEL_POWER_RESET |
     * EDP_FORCE_VDD | EDP_BLC_ENABLE, then wait IDLE_OFF (PP_ON=0,
     * sequencer NONE; state field unmasked in the textbook wait). */
    uint32_t ppCtl = (readReg32(PP_CONTROL) & 0xFFFFu) | PANEL_UNLOCK_REGS_VAL;
    ppCtl &= ~(PANEL_POWER_ON_BIT | PANEL_POWER_RESET_BIT | EDP_FORCE_VDD_BIT | EDP_BLC_ENABLE_BIT);
    writeReg32(PP_CONTROL, ppCtl);
    (void)readReg32(PP_CONTROL); /* posting read */
    (void)waitPpsStatus(this, PP_STATUS_ON_BIT | PP_SEQUENCE_MASK, 0, "panel off");

    IODebug("=== GPU Suspend OK ===");
    mygpuProgress("suspend:done");
    return true;
}

bool MyIntelGPU::gpuResume(void) {
    IODebug("=== GPU Resume ===");
    mygpuProgress("resume:enter");

    if (!fRegs || !isValidRegs()) {
        IODebug("GPU Resume: SKIP — MMIO not available");
        return true;
    }

    /* Step 1: Force wake GT → disable C6
     * (xe_pm_resume → xe_gt_idle_disable_c6) */
    if (!forceWakeGet()) {
        IODebug("Resume: ForceWake FAILED");
        return false;
    }

    /* Step 2: Panel power on
     * (xe_display_pm_resume) */
    panelPowerOn();

    /* Step 3: Restore rings
     * Re-submit tail to kick GPU processing */
    if (fRingRCS) {
        ringSubmit(fRingRCS, fRingCallbacks);
        /* Clear the one-shot gate: work queued before suspend was either
         * submitted by ringSubmit() above or was never staged — a stale
         * workPending=true would make the next kick append a phantom set.
         * Drop the pending batch queue too: entries queued before suspend
         * never had their BB_START emitted, so they are dead work. */
        fRingRCS->workPending = false;
        fRingRCS->pendingCount = 0;
        fRingRCS->pendingHead = 0;
        IODebug("Resume: RCS ring restored (tail=%u)", ringGetTail(fRingRCS));
    }
    if (fRingBCS) {
        ringSubmit(fRingBCS, fRingCallbacks);
        IODebug("Resume: BCS ring restored (tail=%u)", ringGetTail(fRingBCS));
    }

    /* Step 4: Re-enable RC6 for power saving
     * (xe_pm_runtime_resume → xe_gt_idle_enable_c6) */
    rc6Enable();

    forceWakePut();

    IODebug("=== GPU Resume OK ===");
    return true;
}

void MyIntelGPU::dumpPMStatus(void) {
    if (!fRegs || !isValidRegs())
        return;

    IODebug("=== PM Status Dump ===");
    IODebug("  FORCEWAKE_GT   = 0x%08X", readReg32(FORCEWAKE_GT));
    IODebug("  FORCEWAKE_ACK  = 0x%08X", readReg32(FORCEWAKE_ACK_GT));
    IODebug("  RC_CONTROL     = 0x%08X", readReg32(RC_CONTROL));
    IODebug("  RC_STATE       = 0x%08X", readReg32(RC_STATE));
    IODebug("  RC_IDLE_HYST   = 0x%08X", readReg32(RC_IDLE_HYSTERSIS));
    IODebug("  GT_CORE_STATUS = 0x%08X", readReg32(GT_CORE_STATUS_REG));
    IODebug("  PP_CONTROL     = 0x%08X", readReg32(PP_CONTROL));
    IODebug("  PP_STATUS      = 0x%08X", readReg32(PP_STATUS));
    IODebug("  GDRST          = 0x%08X", readReg32(GDRST_REG));
    IODebug("  MISCCPCTL      = 0x%08X", readReg32(MISCCPCTL_REG));
    IODebug("  FWRefCount     = %u", (unsigned int)fFWRefCount);
    IODebug("  RC6Enabled     = %s", fRC6Enabled ? "yes" : "no");
    IODebug("========================");
}

#pragma mark -
#pragma mark - start

/*
 * ─────────────────────────────────────────────────────────────────
 *  bool MyIntelGPU::start(IOService *provider)
 *
 * ✅ MAIN ENTRY POINT Kext
 *
 * Pipeline ( i915_driver_probe + i915_driver_hw_probe):
 *
 *  ┌─────────────────────────────────────┐
 *  │ Phase 1: PCI Enable                 │ ← pci_enable_device()
 *  │   setBusMasterEnable(true)          │
 *  │   setMemoryEnable(true)             │
 *  ├─────────────────────────────────────┤
 *  │ Phase 2: BAR0 Mapping (MMIO Regs)   │ ← i915_driver_mmio_probe()
 *  │   mapDeviceMemoryWithIndex(0)       │
 *  │   → fRegs[*]  for MMIO access       │
 *  ├─────────────────────────────────────┤
 *  │ Phase 3: BAR2 Mapping (Aperture)    │ ← i915_ggtt_probe_hw()
 *  │   mapDeviceMemoryWithIndex(2)       │
 *  │   → fApertureVA, fApertureSize      │
 *  ├─────────────────────────────────────┤
 *  │ Phase 4: Detect Generation          │ ← intel_device_info_runtime_init_early()
 * │ → GMD_ID () │
 * │ → fFakeGen = 12 (native Gen12) │
 *  ├─────────────────────────────────────┤
 *  │ Phase 5: MMIO Addressing            │ ← Native Gen12 pass-through
 *  │   → Legacy table only if required   │
 *  ├─────────────────────────────────────┤
 *  │ Phase 6: GGTT Basic Init            │ ← i915_ggtt_init_hw()
 *  │   → read GTT_SIZE register          │
 *  │   → GGTT TLB invalidate             │
 *  ├─────────────────────────────────────┤
 *  │ Phase 6b: HW Acceleration Init      │ ← intel_ring_submission_setup()
 *  │   → RCS ring init (0x02000)         │   + GEM buffer alloc
 *  │   → BCS ring init (0x22000)         │
 *  │   → Emit HW init commands           │
 *  ├─────────────────────────────────────┤
 *  │ Phase 7: Register Service           │ ← drm_dev_register()
 *  │   → registerService()              │
 *  └─────────────────────────────────────┘
 *
 *  Reference:
 *    i915_driver.c int i915_driver_probe(struct pci_dev *pdev, ...)
 *      line 841 → calls i915_driver_mmio_probe, i915_driver_hw_probe
 *      line 800 → i915_driver_create — create struct
 *
 *    i915_driver.c i915_driver_mmio_probe(struct drm_i915_private *i915)
 *      line 326 → intel_uncore_init_mmio()
 *                 intel_device_info_runtime_init()
 *
 *    i915_driver.c i915_driver_hw_probe(struct drm_i915_private *i915)
 *      line 471 → i915_ggtt_probe_hw()
 *                 i915_ggtt_init_hw()
 *                 pci_set_master()
 * ─────────────────────────────────────────────────────────────────
 */
bool MyIntelGPU::start(IOService *provider) {
    /*
     * ============================================================
     *  Phase 0: Super Call + Validation
     * ============================================================
     *
     * super::start() —
     * IOKit →
     */
    if (!super::start(provider)) {
        IODebug("ERROR: super::start() failed");
        return false;
    }

    /*
     * Phase 5 engine-kick lock — serializes kickCommandSet2() between the
     * IRQ workloop thread (processEngineInterrupt) and client threads
     * (submitClientTaskViaRing).  Must exist before armEngineInterrupts()
     * seeds the first kick at Phase 6, and before any client can submit.
     */
    fEngineLock = IOLockAlloc();
    if (!fEngineLock) {
        IODebug("ERROR: IOLockAlloc() failed — aborting start");
        return false;
    }
    fGucMmioLock = IOLockAlloc();
    if (!fGucMmioLock) {
        IODebug("ERROR: GuC MMIO IOLockAlloc() failed — aborting start");
        return false;
    }
    /* 5.0.421: serialize the forcewake wake transition (see forceWakeGet).
     * Same lifetime rule as fEngineLock: allocated once here, NEVER freed —
     * dangling VCS-client refs may still call forceWake* during teardown. */
    fFWLock = IOLockAlloc();
    if (!fFWLock) {
        IODebug("ERROR: FW IOLockAlloc() failed — aborting start");
        return false;
    }
    /* 5.0.424: VCS submit/reset serialization lock (see fVcsSubmitLock).
     * Same lifetime rule: allocated once here, NEVER freed. */
    fVcsSubmitLock = IOLockAlloc();
    if (!fVcsSubmitLock) {
        IODebug("ERROR: VCS submit IOLockAlloc() failed — aborting start");
        return false;
    }
    /* canaries validate fEngineLock is intact on every getEngineLock() */
    fEngineLockCanaryBefore = MYINTEL_ENGINE_LOCK_MAGIC_BEFORE;
    _engineLockPad0 = 0xDEADBEEF;
    fEngineLockCanaryAfter = MYINTEL_ENGINE_LOCK_MAGIC_AFTER;
    _engineLockPad1 = 0xBEEFDEAD;

    /*
     * start() goto return
     * ( Linux i915) cleanup
     *
     * goto fail
     */
    bool success = false;
    uint32_t barCount = 0;
    bool gEnableDisplayFramebuffer = false; /* Phase 5d gate — see below */
    unsigned int fbFlag = 0;
    unsigned int noMTLFlag = 0;
    bool forceNoMTL = false;

    /*
     * ============================================================
     *  Phase 1: PCI Setup
     * ============================================================
     *
     * IOPCIDevice provider
     * (AppleIntelGraphics IOPCIDevice)
     *
     * Linux-equivalent:
     *   struct pci_dev *pdev = to_pci_dev(dev->dev);
     *   pci_enable_device(pdev);
     *   pci_set_master(pdev);
     */
    fPCIDevice = OSDynamicCast(IOPCIDevice, provider);
    if (!fPCIDevice) {
        IODebug("ERROR: provider is not IOPCIDevice");
        goto fail;
    }

    /*
     * retain() — refcount kext
     * provider release retain
     */
    fPCIDevice->retain();

    /*
     * Enable PCI Memory Space + Bus Mastering
     *
     * command register :
     *   bit 1 = Memory Space Enable (MSE)
     *   bit 2 = Bus Master Enable (BME)
     *
     * Linux:
     *   pci_enable_device(pdev) → set PCI_COMMAND_MEMORY
     *   pci_set_master(pdev)    → set PCI_COMMAND_MASTER
     */
    fPCIDevice->setBusMasterEnable(true);
    fPCIDevice->setMemoryEnable(true);

    IODebug("Phase 1: PCI setup OK");
    mygpuProgress("start:P1");

    /* Arm EDID passthrough as early as possible — WindowServer captures the
     * boot display size within the first ~20s, so the retry loop must start
     * before the slow HW-accel phases follow (they used to delay this to
     * t+50s+, leaving macOS with the 72 DPI fallback for the whole boot). */
    armEDIDPassthrough();

    /*
     * ─── Fallback: kIOPCIConfigBaseAddress0 may not be defined in MacKernelSDK ───
     */
#ifndef kIOPCIConfigBaseAddress0
#define kIOPCIConfigBaseAddress0 0x10
#endif

    /*
     * ============================================================
     *  Phase 2: BAR0 (MMIO) Mapping
     * ============================================================
     *
     * BAR0 = 64-bit prefetchable memory (MMIO registers)
     * ≈ 2MB (0x200000) Gen9+
     *
     * macOS 15.2 VMware Guest note:
     *   IOPCIDevice::mapDeviceMemoryWithRegister() may fail with
     *   exclusive lock or bad flags.  Use getDeviceMemoryWithRegister()
     *   + IOMemoryDescriptor::map() instead.
     *
     * Descriptor strategies (in order):
     *   1. getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0)
     *   2. getDeviceMemoryWithIndex(0)
     *   3. PCI config space raw physical address fallback
     *
     * Mapping strategies (in order):
     *   1. IOMemoryDescriptor::map(kIOMapAnywhere | inhibit)
     *   2. IOMemoryDescriptor::map(kIOMapAnywhere)
     *   3. createMappingInTask(kernel_task, ...)  — legacy path
     */

    /*
     * ── Step 1: Get BAR0 memory descriptor ──
     */
    fMMIODesc = NULL;

    /* Strategy A — register-based (PCI config offset) */
    fMMIODesc = fPCIDevice->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);

    /* Strategy B — index-based */
    if (!fMMIODesc) {
        IODebug("BAR0: getDeviceMemoryWithRegister(0x%X) failed, "
                "trying getDeviceMemoryWithIndex(0)",
                kIOPCIConfigBaseAddress0);
        fMMIODesc = fPCIDevice->getDeviceMemoryWithIndex(0);
    }

    /* Strategy C — PCI config space raw read */
    if (!fMMIODesc) {
        IODebug("BAR0: IOKit methods failed, reading PCI config space directly");
        UInt32 lo = fPCIDevice->configRead32(kIOPCIConfigBaseAddress0);
        UInt32 hi = fPCIDevice->configRead32(kIOPCIConfigBaseAddress0 + 4);
        bool is64 = ((lo & 0x06) == 0x04);
        UInt64 phys = is64 ? ((static_cast<UInt64>(hi & ~0xFU) << 32) | (lo & ~0xFU)) : (lo & ~0xFU);
        IODebug("BAR0: phys=0x%llX 64bit=%d", phys, is64);
        if (phys) {
            fMMIODesc = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(phys), 0x200000,
                                                                kIODirectionInOut);
        }
    }

    if (!fMMIODesc) {
        IODebug("ERROR: Cannot get BAR0 descriptor (all strategies)");
        goto fail;
    }
    fMMIODesc->retain();
    IODebug("BAR0 desc: length=0x%llX", fMMIODesc->getLength());

    /*
     * ── Step 2: Map BAR0 into kernel address space ──
     *
     * Avoid createMappingInTask(kernel_task, ...) on macOS 15+ —
     * kernel_task is restricted → use IOMemoryDescriptor::map().
     */
    {
#if defined(kIOMapCacheInhibit)
        const IOOptionBits kCacheInhibit = kIOMapCacheInhibit;
#elif defined(kIOMapInhibitCache)
        const IOOptionBits kCacheInhibit = kIOMapInhibitCache;
#else
        const IOOptionBits kCacheInhibit = (1UL << kIOMapCacheShift);
#endif
        fMMIOMap = fMMIODesc->map(kIOMapAnywhere | kCacheInhibit);
        if (!fMMIOMap) {
            IODebug("BAR0: map(UC) failed, retrying map(default)");
            fMMIOMap = fMMIODesc->map(kIOMapAnywhere);
        }
        if (!fMMIOMap) {
            IODebug("BAR0: map() failed, retrying createMappingInTask");
            fMMIOMap = fMMIODesc->createMappingInTask(kernel_task, kIOMapAnywhere, 0, fMMIODesc->getLength());
        }
    }

    if (!fMMIOMap) {
        IODebug("ERROR: Cannot map BAR0 MMIO (all strategies)");
        goto fail;
    }

    fRegs = reinterpret_cast<volatile uint8_t *>(fMMIOMap->getVirtualAddress());
    IODebug("Phase 2: BAR0 MMIO mapped at 0x%p (size=0x%llX)", fRegs, fMMIODesc->getLength());
    mygpuProgress("start:P2");

    /*
     * ============================================================
     *  Phase 3: Detect Generation
     * ============================================================
     *
     * fRegs → detect device + GMD_ID
     *
     * Linux: intel_device_info_runtime_init_early()
     */
    detectHardwareGeneration();

    IODebug("Phase 3: Hardware detected — Gen=%u, FakeGen=%u%s", fGraphicsVer, fFakeGen, fUseGmdId ? " (GMD_ID)" : "");
    mygpuProgress("start:P3");

    /*
     * ============================================================
     *  Phase 4: BAR2 (Aperture) Mapping
     * ============================================================
     *
     * BAR2 = 64-bit prefetchable memory (GMADR)
     * = Aperture → CPU-mappable window GGTT
     *
     * Linux:
     *   ggtt->gmadr = pci_resource(pdev, 2);
     *   ggtt->iomap = io_mapping_create_wc(ggtt->gmadr.start,
     *                                       ggtt->mappable_end);
     *
     * macOS:
     *   mapDeviceMemoryWithIndex(2)
     *
     * BAR2 ( gen)
     * getLength() == 0 check
     *
     * detect hardware fFakeGen/fGraphicsVer
     * cache strategy (WC vs UC)
     */
    barCount = fPCIDevice->getDeviceMemoryCount();
    IODebug("Device memory count: %u", barCount);

    /*
     * ── Phase 4: BAR2 (GMADR) discovery — config-space verified ──
     *
     * The device-memory array is ordered by BAR presence (each entry's
     * tag = its config-space offset), NOT by BAR number. On this platform
     * (RPL iGPU) the array is [BAR0(0x10,16MB), BAR2(0x18,aperture),
     * stub(0x30,0x40 bytes)] — so getDeviceMemoryWithIndex(2) returns the
     * stub, never the real aperture. Identify BAR2 via config space.
     * (Note: GSM is NOT a separate BAR — it aliases BAR0+8MB.)
     *
     * Nested scope: keeps locals below the goto-fail jump target.
     */
    {
        UInt32 bar2lo = fPCIDevice->configRead32(kIOPCIConfigBaseAddress2);     /* 0x18 */
        UInt32 bar2hi = fPCIDevice->configRead32(kIOPCIConfigBaseAddress2 + 4); /* 0x1C */
        bool bar2Is64 = ((bar2lo & 0x06) == 0x04);
        UInt64 bar2Phys = static_cast<UInt64>(bar2lo & ~0xFULL);
        if (bar2Is64)
            bar2Phys |= (static_cast<UInt64>(bar2hi & ~0xFULL) << 32);
        IODebug("BAR2: config phys=0x%llX is64=%d", bar2Phys, bar2Is64);

        /* Diagnostic: dump every array entry (tag = config offset) */
        for (unsigned i = 0; i < barCount; i++) {
            IODeviceMemory *d = fPCIDevice->getDeviceMemoryWithIndex(i);
            IOPhysicalLength segLen = 0;
            IOPhysicalAddress segPhys = d ? d->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone) : 0;
            IODebug("BAR2DBG: idx=%u tag=0x%X phys=0x%llX len=0x%llX", i, d ? d->getTag() : 0, segPhys, segLen);
        }

        IOMemoryDescriptor *rawAperture = NULL;
        uint64_t apertureLen = 0;

        /* 1) Prefer the tag-matched descriptor (index-independent) */
        fApertureDesc = fPCIDevice->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
        if (fApertureDesc) {
            apertureLen = fApertureDesc->getLength();
            fApertureDesc->retain();
        }

        /* 2) Raw physical fallback — bypasses any broken array entry entirely */
        if (bar2Phys && apertureLen < 0x1000000ULL) { /* < 16MB → clearly wrong */
            IODebug("BAR2: descriptor len 0x%llX suspicious — using physical fallback", apertureLen);
            apertureLen = 0x10000000ULL; /* 256MB (RPL-U GT1) */
            rawAperture =
                IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)bar2Phys, apertureLen, kIODirectionInOut);
            if (rawAperture) {
                rawAperture->retain();
                if (fApertureDesc) {
                    fApertureDesc->release();
                    fApertureDesc = NULL;
                }
                fApertureDesc = rawAperture;
            }
        }

        /* 3) Map — WC first (it's VRAM), UC as correctness fallback */
        if (fApertureDesc && apertureLen > 0) {
#if defined(kIOMapCacheInhibit)
            const IOOptionBits kApertureInhibit = kIOMapCacheInhibit;
#elif defined(kIOMapInhibitCache)
            const IOOptionBits kApertureInhibit = kIOMapInhibitCache;
#else
            const IOOptionBits kApertureInhibit = (1UL << kIOMapCacheShift);
#endif

            fApertureMap = fApertureDesc->map(kIOMapAnywhere | kIOMapWriteCombined);
            if (!fApertureMap) {
                fApertureMap = fApertureDesc->map(kIOMapAnywhere | kApertureInhibit);
            }
            if (!fApertureMap) {
                fApertureMap = fApertureDesc->map(kIOMapAnywhere);
            }

            if (fApertureMap) {
                fApertureVA = reinterpret_cast<volatile uint8_t *>(fApertureMap->getVirtualAddress());
                fApertureSize = apertureLen;
                OSSynchronizeIO();
                IODebug("Phase 4: BAR2 aperture mapped at 0x%p (size=0x%llX)", fApertureVA, fApertureSize);
                mygpuProgress("start:P4");
            } else {
                IODebug("WARNING: aperture unmappable — continuing (not required for accel)");
            }
        } else {
            IODebug("BAR2: no aperture descriptor — continuing aperture-less");
        }

        if (rawAperture) {
            rawAperture->release();
        } /* map holds its own ref */
    } /* end nested Phase 4 scope */

    /*
     * ============================================================
     *  Phase 5: Build Translation Table
     * ============================================================
     *
     * VCS0, VECS0, Cursor register
     * translateAddress() readReg32 / writeReg32
     */
    buildTranslationTable();

    IODebug("Phase 5: Translation table ready (%d entries)", fTransCount);
    mygpuProgress("start:P5");

    /*
     * ============================================================
     *  Phase 5b: Display / Panel Init
     * ============================================================
     *
     * Initialize display pipeline eDP:
     *    - CDCLK
     *    - DPLL0
     *    - Panel power sequencing
     *    - Backlight PWM
     *
     * In GPU-only mode
     *      this kext must NOT touch display registers — writing DPLL0 /
     *      PP_CONTROL / BLC_PWM on Gen12 RPL disturbs the BIOS/NVRAM
     *      display pipeline (IONDRVFramebuffer) and blacks out the panel.
     *      Evidence 2026-08-13: main-flash boot (fFakeGen detected) ran
     *      initDisplay() -> black screen; backup-flash boot (unknown HW)
     *      skipped it -> screen fine.
     */
    fbFlag = 0;
    noMTLFlag = 0;
    forceNoMTL = PE_parse_boot_argn("-myigpu_nomtl", &noMTLFlag, sizeof(noMTLFlag)) ||
                 (PE_parse_boot_argn("myigpu_nomtl", &noMTLFlag, sizeof(noMTLFlag)) && noMTLFlag != 0);
    /* 5.0.428: accept legacy alias myintelfb too — comments/docs used that name
     * for years while the parser only knew myigpu_fb (silent gate-off trap).
     * 5.0.432: native Gen12 (fFakeGen>=12, e.g. RPL-U 0xA7AC) enables the FB by
     * default — live boots proved MyIntelFramebuffer=0 was purely "arg absent",
     * and the display must exist for IOAccel pairing. Escape hatches unchanged:
     * -myigpu_nomtl, or explicit myigpu_fb=0 / myintelfb=0. */
    {
        const bool fbArgSeen = PE_parse_boot_argn("myigpu_fb", &fbFlag, sizeof(fbFlag)) ||
                               PE_parse_boot_argn("myintelfb", &fbFlag, sizeof(fbFlag));
        const bool fbExplicitOn = fbArgSeen && fbFlag != 0;
        const bool fbExplicitOff = fbArgSeen && fbFlag == 0;
        gEnableDisplayFramebuffer =
            !forceNoMTL && (fbExplicitOn || (!fbExplicitOff && fFakeGen >= 12));
    }
    if (gEnableDisplayFramebuffer && fFakeGen != 0) {
        mygpuProgress("start:P5b-display");
        initDisplay();
        mygpuProgress("start:P5b-done");
    } else {
        IODebug("Phase 5b: Skipping display init (gEnableDisplayFramebuffer=%d fFakeGen=%d)", gEnableDisplayFramebuffer,
                fFakeGen);
    }

    /*
     * ============================================================
     *  Phase 5c: IntelFramebuffer — Object Only (No Interrupts Yet)
     * ============================================================
     *
     * Instance IntelFramebuffer
     * initInterrupts() Kernel Hang
     * Interrupt Controller
     * ExitBootServices
     *
     *  Lazy Init:
     * Interrupt enable safeInitInterrupts()
     * trigger setProperties()
     * IOFramebuffer start()
     *
     *  Debug:
     * log → Phase 5c
     * log → initDisplay() Phase
     * log → Phase 6+
     *
     *  Reference:
     *    i915_irq.c — intel_irq_install (called later, not in probe)
     *─────────────────────────────────────────────────────────────────
     */
#if !MYINTEL_THIN_BRIDGE
    IODebug("Phase 5c: Creating IntelFramebuffer (no interrupts)...");
    mygpuProgress("start:P5c");

    fFramebuffer = new IntelFramebuffer;
    if (fFramebuffer) {
        if (!fFramebuffer->init(NULL)) {
            IODebug("ERROR: IntelFramebuffer::init() failed");
            fFramebuffer->release();
            fFramebuffer = NULL;
        }
    } else {
        IODebug("ERROR: Failed to allocate IntelFramebuffer");
    }
#endif

    IODebug("Phase 5c: Initialized without Interrupts");
    mygpuProgress("start:P5c-done");

    /*
     * ============================================================
     *  Phase 5d: MyIntelFramebuffer — IOFramebuffer Binding (Phase 4)
     * ============================================================
     *
     * IOFramebuffer subclass macOS framebuffer
     * IORegistry (Phase 4)
     *
     * MyIntelFramebuffer :
     * 1. Extend IOFramebuffer IOService
     * 2. display mode 1920x1080 @ 60Hz
     * 3. VRAM descriptor BAR2
     * 4. publish properties IORegistry
     * 5. Vblank interrupt → VSync (Phase 3)
     */
#if !MYINTEL_THIN_BRIDGE
    if (gEnableDisplayFramebuffer) {
        IODebug("Phase 5d: Creating MyIntelFramebuffer (IOFramebuffer)...");
        mygpuProgress("start:P5d");

        fDisplayFramebuffer = new MyIntelFramebuffer;
        if (fDisplayFramebuffer) {
            /*
             * init() — default state
             */
            if (!fDisplayFramebuffer->init(NULL)) {
                IODebug("  ERROR: MyIntelFramebuffer::init() failed");
                fDisplayFramebuffer->release();
                fDisplayFramebuffer = NULL;
            } else {
                /*
                 * attachToParent — IORegistry tree
                 * provider (IOPCIDevice) parent
                 * framebuffer hierarchy GPU
                 */
                if (!fDisplayFramebuffer->attachToParent(provider, gIOServicePlane)) {
                    IODebug("  WARNING: attachToParent failed — continuing");
                }

                /*
                 * Phase 5d hang fix (2.0.212): start()/registerService()/
                 * safeInitInterrupts() are DEFERRED to a workloop timer fired
                 * 30s after Phase 7 — see armDeferredFramebufferStart()
                 * (3270-3276: even deferred, t+1s registration collided with
                 * IONDRVFramebuffer console ownership at Apple-logo stage;
                 * t+30s is the only source-proven safe point — do not shrink).
                 * Running them synchronously here blocked IOKit's serialized
                 * matching / display-wrangler thread (ALIVE ticker proved the
                 * workloop stayed alive while IOKit was stuck → boot hang).
                 * Only new/init/attachToParent stay synchronous — they are
                 * in-memory/registry ops that trigger no service matching.
                 */
                IODebug("  MyIntelFramebuffer allocated+attached; start() deferred to t+30s (workloop)");
            }
        } else {
            IODebug("  ERROR: Failed to allocate MyIntelFramebuffer");
        }

        IODebug("Phase 5d: IOFramebuffer binding phase complete");
        mygpuProgress("start:P5d-done");
    } else {
        IODebug("Phase 5d: SKIPPED MyIntelFramebuffer (GPU-only)");
    }
#endif

    /*
     * ============================================================
     *  Phase 6: GGTT Basic Init
     * ============================================================
     *
     * Read SNB_GMCH_CTRL (PCI 0x50) → GTT PTE array size,
     * map GSM (BAR0 phys + 8MB), fill fGsm/fGttTotal, TLB flush.
     *
     * Linux: i915_ggtt_init_hw() → ggtt_init_hw()
     *                → gen8_gmch_probe() + ggtt_probe_common()
     */
    ggttInitHardware();

    IODebug("Phase 6: GGTT init complete (entries=%u, gsm=%p)", fGttTotal, fGsm);
    mygpuProgress("start:P6");

    /*
     * Phase 4.3 evidence — display mode only:
     * snapshot the BIOS pipeline AFTER GGTT init but BEFORE WindowServer
     * takes over, then re-dump at t+10s to see whether WindowServer /
     * NDRV release disabled plane 1A (frozen-logo hypothesis).
     */
#if !MYINTEL_THIN_BRIDGE
    if (gEnableDisplayFramebuffer) {
        snapshotDisplayState();
        armDelayedDisplayDump();
    }
#endif

    /*
     * ============================================================
     *  Phase 6b: HW Acceleration Init (Ring + GEM)
     * ============================================================
     *
     * RCS + BCS ring buffers, alloc GEM pages, emit init cmds
     *
     * fail start() HW accel init
     * (kext framebuffer-only — boot )
     *
     *  Reference: Linux intel_ring_submission_setup()
     */
    initHardwareAcceleration();

    if (fAccelInitialized) {
        IODebug("Phase 6b: HW Acceleration OK (RCS=%s BCS=%s VCS=%s)", fRingRCS ? "yes" : "no", fRingBCS ? "yes" : "no",
                fRingVCS ? "yes" : "no");

        if (fRingVCS) {
            IOService *vcsNub = new IOService;
            if (vcsNub && vcsNub->init()) {
                vcsNub->attach(this);
                vcsNub->setName(DEC_BUFFER_VCS);
                vcsNub->setProperty("IOUserClientClass", "MyIntelVCSClient");
                vcsNub->setProperty("IOProviderClass", "IOService");
                vcsNub->registerService();
                vcsNub->release();
                IODebug("Phase 6b: %s nub published — user-space can open VCS", DEC_BUFFER_VCS);
            } else {
                IODebug("Phase 6b: %s nub alloc/init failed", DEC_BUFFER_VCS);
                if (vcsNub)
                    vcsNub->release();
            }
        }
    } else {
        IODebug("Phase 6b: HW Acceleration not available (framebuffer mode)");
    }
    mygpuProgress("start:P6b");
#if !MYINTEL_THIN_BRIDGE
    armPlaneSelfTest();
    armFlipTest();
    armBridgeMirror();
#endif
    /*
     * Phase 6b post: arm GT engine interrupts (GPU-only mode only).
     * Ring set 1 already submitted → a RCS0 USER completion IRQ
     * arriving here would kick command set 2 via processEngineInterrupt().
     * Display mode DEFERS the unified master interrupt to
     * safeInitInterrupts() inside the deferred-framebuffer timer (after
     * start() has fully returned). 2.0.225 fix: arming it here during
     * start() wedged the workloop at boot-time loads — the IRQ action
     * runs under the workloop gate, so starting the engine IRQ chain
     * while start() is still on the IOKit boot path stalls the gate and
     * starves the deferred-FB + ALIVE timers (system freeze / inert FB).
     */
#if MYINTEL_THIN_BRIDGE
    armEngineInterrupts();
#else
    if (!fDisplayFramebuffer) {
        armEngineInterrupts();
    }
#endif

    /*
     * ============================================================
     *  Phase 7: Register Service
     * ============================================================
     *
     * registerService() → IOKit service
     * driver ( framebuffer) probe
     *
     * Linux: drm_dev_register() → device node
     *
     * attachToParent(provider, fPCIDevice) —
     * provider tree IOService event
     * (interrupt, power management)
     */
    if (fVramPoolSize > 0) {
        uint64_t vramPoolMB = fVramPoolSize >> 20;
        OSData *mbData = OSData::withBytes(&vramPoolMB, sizeof(vramPoolMB));
        OSData *bytesData = OSData::withBytes(&fVramPoolSize, sizeof(fVramPoolSize));
        if (mbData && bytesData) {
            setProperty("VRAM,totalMB", mbData);
            setProperty("VRAM,memSize", bytesData);
            IOLog("VRAM %llu MB\n", vramPoolMB);
        }
        if (mbData)
            mbData->release();
        if (bytesData)
            bytesData->release();
    }

    startPhase7Media();
    probeGuCAndBootFB(); /* A1+A6: read-only, publishes to IORegistry */
    probeFirmwareDisplay(); /* B1: read-only firmware display truth (myfwprobe=1) */

    setProperty(DEC_BUFFER_IOUserClient, DEC_BUFFER_GPUClient);
    registerService();

#if !MYINTEL_THIN_BRIDGE
    createAcceleratorNode(1);
#endif

    /*
     * Phase 5d hang fix (2.0.212): arm the deferred framebuffer start AFTER
     * our own registerService() returns — the timer fires 30s later on the
     * workloop, i.e. once IOKit's serialized matching/display-wrangler thread
     * is no longer blocked inside our start(). See armDeferredFramebufferStart().
     */
#if !MYINTEL_THIN_BRIDGE
    if (fDisplayFramebuffer) {
        armDeferredFramebufferStart();
    }
#endif

    /*
     * !
     */
    IODebug("Phase 7: Kext start completed successfully");
    mygpuProgress("start:P7-done");
    success = true;
    goto done;

    /*
     * ============================================================
     *  Error Handler — "Fail" Label
     * ============================================================
     *
     * phase → cleanup partial state
     * stop() IOKit
     *
     * ( goto out_err Linux i915_pci_probe)
     */
fail:
    IODebug("FAILED — cleaning up and returning false");
    mygpuProgress("start:FAIL");
    success = false;

    /*
     * stop() will be called by IOService
     * cleanup stop()
     * stop() (defensive)
     */

done:
    return success;
}

#pragma mark -
#pragma mark - stop

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::stop(IOService *provider)
 *
 * Kext — start()
 *
 * Linux: i915_driver_remove() → cleanup mirror probe
 *         intel_uncore_fini_mmio()
 *         i915_ggtt_driver_release()
 *
 * macOS: IOMemoryMap, release IOPCIDevice
 *
 * : IOKit stop() free()
 * error init → stop()
 * free() defense
 * ─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::stop(IOService *provider) {
    /* 2.0.227: set the stopping gate FIRST — blocks deferred arming
     * (safeInitInterrupts / setProperties / deferred timers) from racing
     * this teardown (review CRITICAL: stop() vs deferred arming). */
    fStopping = true;

    IODebug("stop() — releasing resources");
    mygpuProgress("stop:enter");

    rpsDisableHardware();

    /* 2.0.223: final evidence snapshot before teardown — catches the
     * kext-unload path during the display mode shutdown. */
    IOLog("STOP %llu %llu %llu %llu %u %u\n",
              fIrqTotal, fIrqGt0, fIrqGt1, fIrqDisplay, fStormCount, fAliveTick);
#if !MYINTEL_THIN_BRIDGE
    if (fFramebuffer) {
        fFramebuffer->dumpDiagnostics();
    }
    if (fDisplayFramebuffer) {
        fDisplayFramebuffer->dumpDiagnostics();
    }
#endif

    /*
     * Disable the engine interrupt source first — no new IRQ workloop
     * runs (and thus no kickCommandSet2 from processEngineInterrupt)
     * while we tear down rings below. fEngineLock is intentionally
     * NOT freed here — see stop() below (v3.3.4).
     *
     * 2.0.227: remove + release the source here too (review CRITICAL:
     * it was only disabled, never removed from the workloop or released
     * — leaked the source AND left it attached across stop()).
     */
    if (fInterruptEventSource) {
        fInterruptEventSource->disable();
        if (fWorkLoop) {
            fWorkLoop->removeEventSource(fInterruptEventSource);
        }
        fInterruptEventSource->release();
        fInterruptEventSource = NULL;
        IODebug("stop(): engine interrupt source removed + released");
    }

    /*
     * Aperture / MMIO / GSM teardown moved to the END of stop() (just before
     * the workloop release below): every gemBufferDestroy() + restorePlane()
     * in the Phase-5 cleanup needs fGsm/fRegs still mapped — releasing them
     * here first left dangling GGTT PTEs to freed pages and made plane
     * restore a silent no-op.
     */

#if !MYINTEL_THIN_BRIDGE
    /*
     * MyIntelAccelerator (Phase 6c) — detach + release BEFORE framebuffer
     * and BAR teardown. Same discipline as fDisplayFramebuffer below: do
     * NOT call the child's stop() manually (IOKit drives it during
     * terminate/removeKext; a manual double-stop panics).
     */
    if (fAccelerator) {
        IOService *accelParent = OSDynamicCast(IOService, fAccelerator->getParentEntry(gIOServicePlane));
        if (accelParent) {
            fAccelerator->detachFromParent(accelParent, gIOServicePlane);
        }
        fAccelerator->release();
        fAccelerator = NULL;
        IODebug("stop(): accelerator detached+released");
    }

    /*
     * IntelFramebuffer (Interrupt Manager)
     */
    if (fFramebuffer) {
        fFramebuffer->disableInterrupts();
        fFramebuffer->release();
        fFramebuffer = NULL;
    }
#endif

    /*
     * MyIntelFramebuffer deferred-start timer (Phase 5d hang fix).
     * If stop() runs before the t+30s timer fires, cancel + release it —
     * otherwise framebufferStartTimerFired() would start() a freed
     * fDisplayFramebuffer (UAF) after stop() released it below.
     */
    if (fFramebufferStartTimer) {
        fFramebufferStartTimer->cancelTimeout();
        if (fWorkLoop) {
            fWorkLoop->removeEventSource(fFramebufferStartTimer);
        }
        fFramebufferStartTimer->release();
        fFramebufferStartTimer = NULL;
        IODebug("stop(): deferred FB start timer cancelled");
    }

    /*
     * 2.0.227: fDelayedDumpTimer (ALIVE ticker) — same UAF hazard as the
     * FB start timer: it only self-terminates at aliveTick>=60, so stop()
     * before that left a live recurring timer that would fire on the
     * released fFramebuffer below (review CRITICAL: resource leak).
     */
    if (fDelayedDumpTimer) {
        fDelayedDumpTimer->cancelTimeout();
        if (fWorkLoop) {
            fWorkLoop->removeEventSource(fDelayedDumpTimer);
        }
        fDelayedDumpTimer->release();
        fDelayedDumpTimer = NULL;
        IODebug("stop(): ALIVE dump timer cancelled");
    }

    /* Step A: synthetic vblank ticker — same UAF hazard as the timers above. */
    if (fVblankTimer) {
        fVblankTimer->cancelTimeout();
        if (fWorkLoop) {
            fWorkLoop->removeEventSource(fVblankTimer);
        }
        fVblankTimer->release();
        fVblankTimer = NULL;
        IODebug("stop(): vblank ticker cancelled");
    }

    /* Plane self-test teardown: plane may be bound to our GEM buffer —
     * restore IONDRV scanout FIRST, then free the buffer. Reversing the
     * order would leave PLANE_SURF pointing at freed GGTT (black panel). */
    if (fPlaneTestBuf) {
        restorePlane(fPlaneTestBuf);
        gemBufferDestroy(fPlaneTestBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fPlaneTestBuf = NULL;
        IODebug("stop(): plane test buffer restored + destroyed");
    }
    if (fAccelDeferTimer) {
        fAccelDeferTimer->cancelTimeout();
        if (fWorkLoop)
            fWorkLoop->removeEventSource(fAccelDeferTimer);
        fAccelDeferTimer->release();
        fAccelDeferTimer = NULL;
    }
    if (fPlaneTimer) {
        fPlaneTimer->cancelTimeout();
        if (fWorkLoop) {
            fWorkLoop->removeEventSource(fPlaneTimer);
        }
        fPlaneTimer->release();
        fPlaneTimer = NULL;
    }
    /* Flip test teardown: whichever buffer is on-screen gets the plane restored;
     * BOTH buffers then destroyed. Timer cancelled before any of it. */
    if (fFlipTimer) {
        fFlipTimer->cancelTimeout();
        if (fWorkLoop) {
            fWorkLoop->removeEventSource(fFlipTimer);
        }
        fFlipTimer->release();
        fFlipTimer = NULL;
    }
    for (int i = 0; i < 2; i++) {
        if (fFlipBufs[i]) {
            if (fFlipBufs[i]->planeBound)
                restorePlane(fFlipBufs[i]);
            gemBufferDestroy(fFlipBufs[i], (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
            fFlipBufs[i] = NULL;
        }
    }
    if (fBridgeTimer) {
        fBridgeTimer->cancelTimeout();
        if (fWorkLoop)
            fWorkLoop->removeEventSource(fBridgeTimer);
        fBridgeTimer->release();
        fBridgeTimer = NULL;
    }
    if (fEdidNotifier) {
        fEdidNotifier->remove();
        fEdidNotifier->release();
        fEdidNotifier = NULL;
    }
    /* EDID passthrough retry timer — cancel + remove on stop so a pending
     * 2s re-arm never fires on the released object after kext unload. */
    if (fEdidTimer) {
        fEdidTimer->cancelTimeout();
        if (fWorkLoop)
            fWorkLoop->removeEventSource(fEdidTimer);
        fEdidTimer->release();
        fEdidTimer = NULL;
    }
    if (fBridgeBufB && fBridgeBufB->planeBound) {
        /* Only the SHOWN buffer needs restore; if B was bound, A is hidden.
         * restorePlane writes back whichever snapshot the bound one holds. */
        restorePlane(fBridgeBufB);
    }
    if (fBridgeBufB) {
        gemBufferDestroy(fBridgeBufB, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fBridgeBufB = NULL;
    }
    if (fBridgeBuf) {
        if (fBridgeBuf->planeBound)
            restorePlane(fBridgeBuf);
        gemBufferDestroy(fBridgeBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fBridgeBuf = NULL;
    }
    /* S3/S5: last ownership check before the pool and rings are torn down.
     * The interrupt source is already removed here, so a busy engine falls
     * through to the watchdog reset instead of spinning. */
    (void)drainBcsOwnership();
    for (uint32_t i = 0; i < fBcsBatchPoolCount && i < kMyIntelBcsPoolSize; i++) {
        if (fBcsBatchPool[i]) {
            gemBufferDestroy(fBcsBatchPool[i], (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
            fBcsBatchPool[i] = NULL;
        }
    }
    fBcsBatchPoolCount = 0;
    if (fBcsFenceBuf) {
        gemBufferDestroy(fBcsFenceBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fBcsFenceBuf = NULL;
    }
    if (fRcsFenceBuf) {
        gemBufferDestroy(fRcsFenceBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fRcsFenceBuf = NULL;
    }
    if (fMilestoneBBatch) {
        gemBufferDestroy(fMilestoneBBatch, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fMilestoneBBatch = NULL;
    }
    if (fMilestoneBCopy) {
        gemBufferDestroy(fMilestoneBCopy, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fMilestoneBCopy = NULL;
    }
    if (fMilestoneBSurface) {
        gemBufferDestroy(fMilestoneBSurface, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fMilestoneBSurface = NULL;
    }
    fMilestoneBLastSeqno = 0;
    fMilestoneBBusy = 0;
    fBcsSeqno = 0;
    fBcsFenceCompleted = 0;
    fBcsPubSubmitted = 0;
    fBcsPubCompleted = 0;
    fBcsPubValid = false;
    fPerfLastDev = 0;
    fPerfLastRen = 0;
    fPerfLastBlit = 0;
    fPerfLastTime = 0;
    fPerfInit = false;
    fPerfUtilDev = 0;
    fPerfUtilRen = 0;
    fPerfUtilBlit = 0;
    fPerfBusyUntilNs = 0;
    for (uint32_t i = 0; i < kMyIntelBcsPoolSize; i++) {
        fBcsSlotSeqno[i] = 0;
        fBcsSlotPostfix[i] = 0;
    }
    if (fAccelBatchSrcBuf) {
        gemBufferDestroy(fAccelBatchSrcBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fAccelBatchSrcBuf = NULL;
    }
    if (fAccelBatchBuf) {
        gemBufferDestroy(fAccelBatchBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fAccelBatchBuf = NULL;
    }

#if !MYINTEL_THIN_BRIDGE
    /*
     * MyIntelFramebuffer (IOFramebuffer Binding)
     */
    if (fDisplayFramebuffer) {
        /*
         * NOTE: Do NOT call fDisplayFramebuffer->stop() manually.
         * IOKit calls stop() on child IOServices itself during
         * terminate/removeKext — calling it here caused a double-stop:
         * IOFramebuffer::stop() dereferenced a NULL ivar (offset 0x120)
         * → kernel panic (page fault) on macOS 13.7.
         * Only detach + release.
         */
        fDisplayFramebuffer->detachFromParent(fPCIDevice, gIOServicePlane);
        fDisplayFramebuffer->release();
        fDisplayFramebuffer = NULL;
    }
#endif

    /*
     * PCI Device (retain start)
     */
    if (fPCIDevice) {
        fPCIDevice->release();
        fPCIDevice = NULL;
    }

    /*
     * ─────────────────────────────────────
     *  Phase 5 Cleanup — Destroy Rings + GEM Buffers
     * ─────────────────────────────────────
     */
    if (fScratchBuf) {
        gemBufferDestroy((MyIntelGEMBuffer *)fScratchBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline,
                         this);
        fScratchBuf = NULL;
        fScratchPte = 0;
        gemBufferSetScratch(0, 0xFFFFFFFFU);
    }
    if (fRingRCS) {
        ringDestroy(fRingRCS, fRingCallbacks);
        fRingRCS = NULL;
    }
    if (fRingBCS) {
        ringDestroy(fRingBCS, fRingCallbacks);
        fRingBCS = NULL;
    }
    if (fRingVCS) {
        ringDestroy(fRingVCS, fRingCallbacks);
        fRingVCS = NULL;
    }
    if (fRingVCS2) {
        ringDestroy(fRingVCS2, fRingCallbacks);
        fRingVCS2 = NULL;
    }
    if (fRingVECS) {
        ringDestroy(fRingVECS, fRingCallbacks);
        fRingVECS = NULL;
    }

    /* Free GEM buffers for rings */
    if (fGemRingRCS) {
        gemBufferDestroy(fGemRingRCS, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fGemRingRCS = NULL;
    }
    if (fGemRingBCS) {
        gemBufferDestroy(fGemRingBCS, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fGemRingBCS = NULL;
    }
    if (fGemRingVCS) {
        gemBufferDestroy(fGemRingVCS, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fGemRingVCS = NULL;
    }
    if (fGemRingVCS2) {
        gemBufferDestroy(fGemRingVCS2, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fGemRingVCS2 = NULL;
    }
    if (fGemRingVECS) {
        gemBufferDestroy(fGemRingVECS, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        fGemRingVECS = NULL;
    }

    /* Free ring callbacks struct */
    if (fRingCallbacks) {
        IOFree(fRingCallbacks, sizeof(MyIntelRingCallbacks));
        fRingCallbacks = NULL;
    }

    /* v3.3.4: fEngineLock is deliberately NEVER freed (see free()).
     * The lock is allocated once in start() and lives for the lifetime of
     * the object. Rationale: VCS clients may still hold a dangling reference
     * to this object during teardown (engineReset in flight), and any
     * IOLockFree + free-zone reuse turns every later fEngineLock access into
     * a GPF — exactly the two panics we fixed. The lock itself is a small,
     * process-local allocation, so intentionally leaking it is the safe
     * choice. */

    /* Release the accel-init forcewake pin so the GT can power-gate again
     * after teardown (see the pin site in accel init). */
    if (fFWPinned) {
        fFWPinned = false;
        forceWakePut();
    }

    fAccelInitialized = false;

    /*
     * Aperture / MMIO / GSM teardown — LAST, after all GEM destroys and the
     * forcewake unpin above (forceWakePut needs fRegs). See the note at the
     * top of stop() for why this block lives here.
     */
    if (fApertureMap) {
        fApertureMap->release();
        fApertureMap = NULL;
    }
    if (fApertureDesc) {
        fApertureDesc->release();
        fApertureDesc = NULL;
    }
    fApertureVA = NULL;
    fApertureSize = 0;

    if (fMMIOMap) {
        fMMIOMap->release();
        fMMIOMap = NULL;
    }
    if (fMMIODesc) {
        fMMIODesc->release();
        fMMIODesc = NULL;
    }
    fRegs = NULL;

    if (fGSMMap) {
        fGSMMap->release();
        fGSMMap = NULL;
    }
    if (fGSMDesc) {
        fGSMDesc->release();
        fGSMDesc = NULL;
    }
    fGsm = NULL;
    fGttTotal = 0;
    fStolenBase = 0;
    fStolenSize = 0;

    /*
     * 2.0.227: release the lazy workloop (retained in getWorkLoop()).
     * All event sources are removed above, so nothing can re-enter it.
     * NULL it so a defensive free() does not double-release.
     */
    if (fWorkLoop) {
        fWorkLoop->release();
        fWorkLoop = NULL;
    }

    /*
     * reset translation state
     */
    fTransCount = 0;
    fFakeGen = 0;

    /*
     * super (IOService stop)
     */
    super::stop(provider);

    IODebug("stop() — done");
}

/*!
 * @brief Create IOUserClient bridge (IOServiceOpen handler)
 *
 * Factory that returns a *started* MyIntelGPUClient.
 *
 * XNU's is_io_service_open_extended (IOUserClient.cpp) does NOT call
 * attach()/start() on the client after this factory returns — it goes
 * straight to reserve()/registerOwner(). So this factory must drive the
 * full lifecycle itself, mirroring the default IOService::newUserClient
 * (IOService.cpp): initWithTask → attach(this) → start(this).
 *
 * Without start(), fProvider stays NULL and externalMethod() returns
 * kIOReturnNotReady (0xe00002d8).
 */
IOReturn MyIntelGPU::newUserClient(task_t resettingTask, void *securityID, UInt32 type, OSDictionary *properties,
                                   IOUserClient **handler) {
    if (!handler)
        return kIOReturnBadArgument;

    MyIntelGPUClient *client = new MyIntelGPUClient;
    if (!client)
        return kIOReturnNoMemory;

    if (!client->initWithTask(resettingTask, securityID, type)) {
        client->release();
        return kIOReturnError;
    }

    if (!client->attach(this)) {
        client->release();
        return kIOReturnError;
    }

    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }

    *handler = client;
    IODebug("newUserClient: client started %p", resettingTask);
    return kIOReturnSuccess;
}

#pragma mark -
#pragma mark - Gen11 GT Engine Interrupt Path (GPU-only mode)

/*
 * ─────────────────────────────────────────────────────────────────
 *  IOWorkLoop* MyIntelGPU::getWorkLoop(void)
 * ─────────────────────────────────────────────────────────────────
 */
IOWorkLoop *MyIntelGPU::getWorkLoop(void) {
    /* 2.0.227: stop() released fWorkLoop — never lazily re-create one
     * during/after teardown (leak + timers on a dead workloop). */
    if (fStopping) {
        return NULL;
    }
    if (!fWorkLoop) {
        fWorkLoop = IOWorkLoop::workLoop();
        if (fWorkLoop) {
            fWorkLoop->retain();
        }
    }
    return fWorkLoop;
}

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::armEngineInterrupts(void)
 *
 *  GPU-only mode: MyIntelGPU owns PCI interrupt
 *  vector index 0.  Display mode keeps IntelFramebuffer's own source
 *  (index 0) untouched — this path refuses to double-arm.
 *
 *  DEFAULT ON: the HW enable chain is always attempted.
 *
 *  Enable chain = gen11_gt_irq_postinstall():
 *    RCS0/BCS_RSVD_INTR_MASK = ~smask  (0x190090 / 0x1900a0)
 *    RENDER_COPY_INTR_ENABLE = dmask   (0x190030)
 *    GFX_MSTR_IRQ            = MASTER  (0x190010)  ← last
 * ─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::armEngineInterrupts(void) {
    const bool gEnableGtInterrupts = true;

    /* 2.0.227: stop() gate — never arm during teardown (review CRITICAL:
     * stop() vs deferred arming race; setProperties can fire from a user
     * thread at any moment). */
    if (fStopping) {
        IODebug("armEngineInterrupts: SKIP (stop() in progress)");
        return;
    }

    /* 2.0.227: atomic claim instead of check-then-set — the old
     * `if (fInterruptsArmed) return;` + set-at-end left a window where
     * two callers (setProperties thread + workloop) both passed the check
     * and double-armed (double event source + double HW enable chain).
     * OSCompareAndSwap claims the flag BEFORE the enable chain runs.
     */
    if (!OSCompareAndSwap(false, true, &fInterruptsArmed)) {
        IODebug("armEngineInterrupts: already armed");
        return;
    }

    int irqIndex = 0;
    for (int i = 0; i < 8; i++) {
        int irqType = 0;
        if (fPCIDevice->getInterruptType(i, &irqType) == kIOReturnSuccess &&
            (irqType & (kIOInterruptTypePCIMessaged | kIOInterruptTypePCIMessagedX))) {
            irqIndex = i;
            break;
        }
    }

    fInterruptEventSource = IOFilterInterruptEventSource::filterInterruptEventSource(
        this, &MyIntelGPU::sInterruptHandler, &MyIntelGPU::sInterruptFilter, fPCIDevice, irqIndex);
    fIrqFilterActive = (fInterruptEventSource != NULL);
    if (!fInterruptEventSource) {
        IODebug("armEngineInterrupts: WARNING — no filter source for vector %d, using plain source", irqIndex);
        fInterruptEventSource =
            IOInterruptEventSource::interruptEventSource(this, &MyIntelGPU::sInterruptHandler, fPCIDevice, irqIndex);
        fIrqFilterActive = false;
    }
    if (!fInterruptEventSource) {
        IODebug("armEngineInterrupts: ERROR — no interrupt source (index %d)", irqIndex);
        fInterruptsArmed = false;
        return;
    }
    IODebug("armEngineInterrupts: vector=%d mode=%s", irqIndex, fIrqFilterActive ? "MSI-filter" : "plain");

    IOWorkLoop *wl = getWorkLoop();
    if (!wl || wl->addEventSource(fInterruptEventSource) != kIOReturnSuccess) {
        IODebug("armEngineInterrupts: ERROR — addEventSource failed");
        fInterruptEventSource->release();
        fInterruptEventSource = NULL;
        fInterruptsArmed = false;
        fIrqFilterActive = false;
        return;
    }
    fInterruptEventSource->enable();

    /* gen11_gt_irq_reset() — clear/disable bank 0 + 1 before arming so no
     * stale pending GT interrupt can fire the instant the master latch
     * goes live (mirrors i915 gen11_gt_irq_reset(): enable=0, mask=~0). */
    writeReg32(GEN11_RCS0_RSVD_INTR_MASK, ~0u);
    writeReg32(GEN11_BCS_RSVD_INTR_MASK, ~0u);
    writeReg32(GEN11_VCS0_VCS1_INTR_MASK, ~0u);
    writeReg32(GEN11_VCS2_VCS3_INTR_MASK, ~0u);   /* VDBOX2/3 (Gen12) */
    writeReg32(GEN11_VECS0_VECS1_INTR_MASK, ~0u); /* VEBOX0/1 (Gen12) */
    writeReg32(GEN11_RENDER_COPY_INTR_ENABLE, 0);
    writeReg32(GEN11_VCS_VECS_INTR_ENABLE, 0);
    readReg32(GEN11_VCS_VECS_INTR_ENABLE); /* posting read */

    /* gen11_gt_irq_postinstall() — masked regs first, master latch last.
     * VCS/VECS use ~dmask (i915 gen11 line 313-314); RCS/BCS use ~smask. */
    writeReg32(GEN11_RCS0_RSVD_INTR_MASK, ~GEN11_GT_SMASK);
    writeReg32(GEN11_BCS_RSVD_INTR_MASK, ~GEN11_GT_SMASK);
    writeReg32(GEN11_VCS0_VCS1_INTR_MASK, ~GEN11_GT_DMASK);
    writeReg32(GEN11_VCS2_VCS3_INTR_MASK, ~GEN11_GT_DMASK);
    writeReg32(GEN11_VECS0_VECS1_INTR_MASK, ~GEN11_GT_DMASK);
    writeReg32(GEN11_VCS_VECS_INTR_ENABLE, GEN11_GT_DMASK);
    writeReg32(GEN11_RENDER_COPY_INTR_ENABLE, GEN11_GT_DMASK);
    writeReg32(GEN11_GFX_MSTR_IRQ, GEN11_MASTER_IRQ);
    readReg32(GEN11_GFX_MSTR_IRQ); /* posting read */

    IODebug("armEngineInterrupts: armed smask=%X dmask=%X", GEN11_GT_SMASK, GEN11_GT_DMASK);

    /*
     * Set 1 was submitted during initHardwareAcceleration — before the
     * master IRQ latch went live — so its USER_INTERRUPT was dropped.
     * Kick set 2 now: with the latch enabled the completion IRQ must
     * reach processEngineInterrupt (first-kick → FIFO wakeup chain).
     */
    if (fRingRCS && gEnableGtInterrupts) {
        fRingRCS->workPending = true; /* seed the one-shot set-2 round trip */
        kickCommandSet2();
    }
}

bool MyIntelGPU::sInterruptFilter(OSObject *owner, IOFilterInterruptEventSource *sender) {
    (void)sender;
    MyIntelGPU *self = OSDynamicCast(MyIntelGPU, owner);
    if (!self || self->fStopping) {
        return false;
    }

    uint32_t master = self->readReg32(GEN11_GFX_MSTR_IRQ);
    if (!master) {
        return false;
    }

    if (!(master & (GEN11_GT_DW_IRQ(0) | GEN11_GT_DW_IRQ(1) | GEN11_DISPLAY_IRQ))) {
        self->writeReg32(GEN11_GFX_MSTR_IRQ, master);
        self->readReg32(GEN11_GFX_MSTR_IRQ);
        return false;
    }

    self->writeReg32(GEN11_GFX_MSTR_IRQ, 0);
    self->readReg32(GEN11_GFX_MSTR_IRQ);
    self->fPendingMaster = master;
    return true;
}

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::sInterruptHandler(OSObject*, IOInterruptEventSource*, int)
 *
 *  Mirrors i915 gen11_irq_handler():
 *    master_ctl = read(GFX_MSTR_IRQ); if (!master_ctl) return;
 *    write(GFX_MSTR_IRQ, master_ctl);          ← ack served master bits
 *    if (master_ctl & GEN11_GT_DW_IRQ(0)) → processEngineInterrupt(0)
 *    if (master_ctl & GEN11_GT_DW_IRQ(1)) → processEngineInterrupt(1)
 *    if (master_ctl & GEN11_DISPLAY_IRQ)  → fFramebuffer->handleInterrupt()
 *    write(GFX_MSTR_IRQ, GEN11_MASTER_IRQ);    ← re-enable master latch
 * ─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::sInterruptHandler(OSObject *target, IOInterruptEventSource *sender, int count) {
    (void)sender;
    (void)count;

    MyIntelGPU *self = OSDynamicCast(MyIntelGPU, target);
    if (!self) {
        return;
    }

    uint32_t master_ctl = self->fPendingMaster;
    self->fPendingMaster = 0;
    if (!master_ctl) {
        master_ctl = self->readReg32(GEN11_GFX_MSTR_IRQ);
        if (!master_ctl) {
            return;
        }
        self->writeReg32(GEN11_GFX_MSTR_IRQ, master_ctl);
        self->readReg32(GEN11_GFX_MSTR_IRQ);
    }

    self->fIrqTotal++;

    /* 2.0.229: mark IRQ-servicing path so forceWakeGet() and
     * ringSubmitExeclists() take the non-blocking fast path (i915
     * gen11_gt_irq_handler() never forcewakes — the engine that raised
     * USER IRQ is by definition awake). */
    self->fInIrqContext = true;

    if (self->fIrqTotal == 1) {
        /* 2.0.227: defer the NVRAM marker — mygpuProgress() does
         * IORegistryEntry::fromPath + setProperty (registry/NVRAM access)
         * which is unsafe from the IRQ-servicing path (review CRITICAL).
         * Flag it; the ALIVE ticker (workloop context) writes the marker.
         * IOLog is safe here and keeps the immediate visibility. */
        self->fFirstIrqSeen = true;
        IOLog("");
    }

    if (master_ctl & GEN11_GT_DW_IRQ(0)) {
        self->fIrqGt0++;
        self->processEngineInterrupt(0);
    }
    if (master_ctl & GEN11_GT_DW_IRQ(1)) {
        self->fIrqGt1++;
        self->processEngineInterrupt(1);
    }
    if (master_ctl & GEN11_DISPLAY_IRQ) {
        self->fIrqDisplay++;
#if !MYINTEL_THIN_BRIDGE
        if (self->fFramebuffer) {
            self->fFramebuffer->handleInterrupt();
        }
#endif
    }

    /* re-enable the global master latch for the next interrupt */
    self->writeReg32(GEN11_GFX_MSTR_IRQ, GEN11_MASTER_IRQ);
    self->readReg32(GEN11_GFX_MSTR_IRQ); /* posting read */

    /*
     * ── 2.0.223 evidence harness: IRQ storm detection + summary logs ──
     * Storm window = one ALIVE-tick interval (5s, display mode only):
     * if >10k master IRQs arrive within a single tick that is a storm
     * (60Hz vblank is only ~300/tick). Mach timebase APIs are not
     * exported by MacKernelSDK, so we reuse the alive ticker counter.
     */
    if (self->fStormTick != self->fAliveTick) {
#if !MYINTEL_THIN_BRIDGE
        if (self->fStormCount > 10000 && self->fDisplayFramebuffer) {
            IOLog("STORM %u %llu %llu %llu %llu\n",
                  self->fStormCount, self->fIrqTotal, self->fIrqGt0, self->fIrqGt1, self->fIrqDisplay);
        }
#endif
        self->fStormTick = self->fAliveTick;
        self->fStormCount = 0;
    }
    self->fStormCount++;

#if !MYINTEL_THIN_BRIDGE
    if (self->fDisplayFramebuffer && (self->fIrqTotal < 20 || (self->fIrqTotal % 100000) == 0)) {
        IOLog("IRQ %llu %X %llu %llu %llu\n", self->fIrqTotal, master_ctl, self->fIrqGt0, self->fIrqGt1, self->fIrqDisplay);
    }
#endif

    self->fInIrqContext = false;
}

void MyIntelGPU::processCsbAndFences(uint32_t csbWritePtr) {
    MyIntelRing *ring = fRingRCS;
    if (!ring || !ring->hwspVaddr) {
        return;
    }

    uint32_t wr = csbWritePtr;
    if (wr >= HWS_CSB_ENTRIES_GEN11) {
        wr = ring->hwspVaddr[HWS_CSB_WRITE_DWORD];
    }
    if (wr >= HWS_CSB_ENTRIES_GEN11) {
        return;
    }

    uint32_t rd = fCsbReadPtr;
    if (rd >= HWS_CSB_ENTRIES_GEN11) {
        rd = 0;
    }

    uint32_t drained = 0;
    while (rd != wr && drained < HWS_CSB_ENTRIES_GEN11) {
        uint32_t lo = ring->hwspVaddr[HWS_CSB_BUF0_DWORD + rd * 2];
        uint32_t hi = ring->hwspVaddr[HWS_CSB_BUF0_DWORD + rd * 2 + 1];
        IODebug("processCsbAndFences: CSB[%02u]=0x%08X_%08X", rd, hi, lo);
        rd = (rd + 1) % HWS_CSB_ENTRIES_GEN11;
        drained++;
    }
    fCsbReadPtr = rd;

    uint32_t seqno = ring->hwspVaddr[HWS_SEQNO_DWORD];
    if (seqno && seqno != fLastHwspSeqno) {
        fLastHwspSeqno = seqno;
        IODebug("processCsbAndFences: HWSP seqno=%u", seqno);
        cleanupInFlightBatches(ring);
    }
}

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::processEngineInterrupt(uint32_t bank)
 *
 *  Mirrors i915 gen11_gt_irq_handler() + gen11_gt_engine_identity():
 *    1. read GEN11_GT_INTR_DW(bank) — empty ⇒ return
 *    2. write GEN11_IIR_REG_SELECTOR(bank) = intr_dw
 *    3. poll GEN11_INTR_IDENTITY_REG(bank) until DATA_VALID
 *       (max ~100us — i915 udelay(1) per attempt; break early)
 *    4. decode class/instance/intr; RCS0 USER → kickCommandSet2()
 *    5. clear identity by writing the read value back (DATA_VALID)
 *    6. clear GT_INTR_DW(bank) by writing intr_dw back
 * ─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::processEngineInterrupt(uint32_t bank) {
    uint32_t intr_dw = readReg32(GEN11_GT_INTR_DW(bank));
    if (!intr_dw) {
        return;
    }

    /*
     * 2.0.229 (ปฏิบัติการแหกตำรา): mirror i915 gen11_gt_bank_handler()
     * exactly — serve each set bit via its OWN IIR selector write.
     *
     * Old code wrote the whole intr_dw to GEN11_IIR_REG_SELECTOR once and
     * read a single identity → when TWO engines raised interrupts in the
     * same bank (e.g. RCS0 USER + BCS0), the selector pointed at one
     * identity, the other engine's bit was cleared by the final
     * GEN11_GT_INTR_DW write without ever being served → completion IRQ
     * silently dropped → ring work stuck.
     *
     * i915 gen11_gt_bank_handler():
     *   intr_dw = raw_reg_read(GT_INTR_DW);
     *   for_each_set_bit(bit, &intr_dw, 32) {
     *       ident = gen11_gt_engine_identity(bank, bit);  // selector=BIT(bit)
     *       gen11_gt_identity_handler(gt, ident);
     *   }
     *   raw_reg_write(GT_INTR_DW, intr_dw);  // clear AFTER served
     */
    for (uint32_t bit = 0; bit < 32; bit++) {
        if (!(intr_dw & (1u << bit))) {
            continue;
        }

        /* Select THIS bit's IIR entry (i915 writes BIT(bit), not the whole dw) */
        writeReg32(GEN11_IIR_REG_SELECTOR(bank), (1u << bit));

        for (int attempts = 0; attempts < 100; attempts++) {
            uint32_t ident = readReg32(GEN11_INTR_IDENTITY_REG(bank));
            if (ident & GEN11_INTR_DATA_VALID) {
                uint32_t engineClass = (ident & GEN11_INTR_ENGINE_CLASS_MASK) >> 16;
                uint32_t engineInst = (ident & GEN11_INTR_ENGINE_INSTANCE_MASK) >> 20;
                uint32_t engineIntr = ident & GEN11_INTR_ENGINE_INTR_MASK;

                IODebug("processEngineInterrupt: bank=%u bit=%u id=%X cls=%u inst=%u intr=%X", bank, bit, ident,
                        engineClass, engineInst, engineIntr);

                if (bank == 0 && bit == 0) {
                    processCsbAndFences(ident & 0xFFFF);
                }

                /* RCS0 = render class 0, instance 0 → USER = ring completion
                 * (set 1 or set 2 — both end in MI_USER_INTERRUPT) */
                /* media-class (VCS) USER_INTERRUPT — completion signal for fences.
                 * engineIntr bit 0 = USER interrupt for every class; class 1 = MEDIA. */
                if (engineClass == 1 && (engineIntr & GT_RENDER_USER_INTERRUPT)) {
                    uint32_t n = __sync_fetch_and_add(&fMediaUserIrqCount, 1) + 1;
#if !MYINTEL_THIN_BRIDGE
                    static uint32_t sLastMediaIrqLogged = 0;
                    if (n - sLastMediaIrqLogged >= 10 || sLastMediaIrqLogged == 0) {
                        sLastMediaIrqLogged = n;
                        IOLog("media %u %u %u\n", n, engineClass, engineInst);
                    }
#else
                    (void)n;
#endif
                }

                if (engineClass == 0 && engineInst == 0 && (engineIntr & GT_RENDER_USER_INTERRUPT)) {
                    static bool sFirstRcsKick = true;
                    if (sFirstRcsKick) {
                        IODebug("processEngineInterrupt: FIRST RCS0 USER IRQ — kicking set 2");
                        sFirstRcsKick = false;
                    }
                    kickCommandSet2();
                }

                /* BCS0 = COPY class 3: USER interrupt = the blitter retired a
                 * batch. Without this branch the fence words were only sampled
                 * from the ioctl path, so pool slots stayed leased and the
                 * pending queue wedged at RING_PENDING_MAX (kIOReturnBusy).
                 * Runs on the IRQ workloop → strictly non-blocking. */
                if (engineClass == 3 && (engineIntr & GT_RENDER_USER_INTERRUPT))
                    bcsCompletionIrq();

                /* clear identity: write DATA_VALID back (i915 same) */
                writeReg32(GEN11_INTR_IDENTITY_REG(bank), ident);
                break;
            }
            IODelay(1); /* 1us per attempt — ~100us worst case, i915 udelay(1) */
        }
    }

    /* clear served bits at the bank level — AFTER all bits served
     * (i915: "Clear must be after shared has been served for engine") */
    writeReg32(GEN11_GT_INTR_DW(bank), intr_dw);
    readReg32(GEN11_GT_INTR_DW(bank)); /* posting read */
}

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::vcsFlushPendingQueue(void)
 *
 *  2.0.255: called from engineReset after a GDRST domain reset. Every
 *  batch queued while the engine was wedged is unrecoverable (its ring
 *  position was rewound) and would otherwise fill the pending queue to
 *  RING_PENDING_MAX, making every subsequent submit return kIOReturnBusy.
 * ─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::vcsFlushPendingQueue(void) {
    IOLock *lock = getEngineLock();
    if (!lock) {
        return;
    }
    IOLockLock(lock);
    if (fRingVCS) {
        IODebug("vcsFlushPendingQueue: dropping %u dead pending batch(es)", fRingVCS->pendingCount);
        fRingVCS->pendingCount = 0;
        fRingVCS->pendingHead = 0;
        fRingVCS->workPending = false;
        /* engineReset rewound the HW fetch point (GDRST + HEAD/TAIL=0);
         * software ring cursors must follow or space leaks to zero */
        ringResetSoftware(fRingVCS);
    }
    IOLockUnlock(lock);
}

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::kickCommandSet2(void)
 *
 *  Asynchronous wakeup after a RCS0 USER completion IRQ.
 *  Appends set 2 (flush + NOOP + USER_INTERRUPT — same shape as
 *  set 1) and re-submits through the execlists LRC path
 *  (lrcUpdateRingRegs + EL_CTRL_LOAD kick).
 *
 *  Work gate: submits only when ring->workPending is set — every set
 *  ends with MI_USER_INTERRUPT, so an unconditional kick would re-arm
 *  itself forever (each completion IRQ → kick → new USER_INTERRUPT →
 *  next IRQ, ~1.2ms chain, CPU never idle). The gate makes the
 *  validation chain one-shot: armEngineInterrupts() seeds
 *  workPending=true for a single set-2 round trip, then the ring
 *  idles until the client queues more work.
 * ─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::kickCommandSet2(void) {
    IOLock *lock = getEngineLock();
    if (!lock) {
        IODebug("kickCommandSet2: SKIP (engine lock not allocated)");
        return;
    }
    /* Workloop-safety (2.0.225): the IRQ action runs under the IOKit
     * workloop gate, so it must never block on this mutex — a contended
     * lock here (start()'s synchronous seed kick) would stall the gate
     * and starve the deferred-FB + ALIVE timers → boot hang. Try-lock
     * and skip: the idle gate in kickRingLocked makes a skipped kick
     * benign (ring stays consistent; the next IRQ retries). */
    if (!IOLockTryLock(lock)) {
        /* 2.0.227: don't drop the kick silently — a skipped kick leaves
         * workPending=true with no pending IRQ to retry it (review
         * CRITICAL: TryLock skip drops work). Flag it; the ALIVE ticker
         * and the next submitClientTaskViaRing() retry it. */
        fKickPending = true;
        IODebug("kickCommandSet2: SKIP — engine lock busy (non-blocking, retry pending)");
        return;
    }
    kickRingLocked(fRingRCS);
    kickRingLocked(fRingBCS); /* BCS: blitter tasks (taskType=kMyIntelTaskTypeBcsBlit) */
    IOLockUnlock(lock);
    fKickPending = false; /* 2.0.227: kick delivered — clear retry flag */
}

void MyIntelGPU::kickRingLocked(MyIntelRing *ring) {
    if (!fAccelInitialized || !ring || !fRingCallbacks) {
        IODebug("kickCommandSet2: SKIP (accel=%d ring=%p cb=%p)", fAccelInitialized, ring, fRingCallbacks);
        return;
    }
    if (!ringIsInitialized(ring)) {
        IODebug("kickCommandSet2: SKIP (ring not initialized)");
        return;
    }
    if (!ring->workPending && ring->pendingCount == 0) {
        IODebug("kickCommandSet2: idle — no pending work, SKIP (chain stops)");
        return;
    }

    rpsNotifyEngineActivity();
    /* Bounded reclaim wait: ringPollCompletion() now advances head/space from
     * the LRC image, so this can actually recover. Kept short (1 ms) because
     * the path also runs from the BCS completion IRQ under the engine lock. */
    for (uint32_t w = 0; w < 10 && ring->space < 128u; w++) {
        ringPollCompletion(ring);
        if (ring->space >= 128u)
            break;
        IODelay(100);
    }
    IODebug("kickCommandSet2: pre head=%u tail=%u space=%u (appending set 2)", ring->head, ring->tail, ring->space);

    /* False-full recovery (measured 2026-12-22, BCS): when every batch we
     * ever submitted has retired (fence words landed, so no pool slot is
     * leased) the HW head can sit one cacheline PAST our tail. The used-bytes
     * math then reads a full ring (head=8184 tail=8120 → space=0) and the
     * pending queue can never drain. Rewind the software cursors ONLY on that
     * fence evidence — never when a slot is still in flight. */
    if (ring->space == 0 && ring->pendingCount > 0 && ring == fRingBCS) {
        bool allRetired = true;
        for (uint32_t i = 0; i < kMyIntelBcsPoolSize; i++)
            if (fBcsSlotSeqno[i]) {
                allRetired = false;
                break;
            }
        if (allRetired) {
            IOLog("[kick] false-full h=%X t=%X -> resync\n", ring->head, ring->tail);
            ringResetSoftware(ring);
        }
    }

    if (!ringEmitFlushDW(ring, true, true)) {
        /* Storm guard: never re-submit a stuck tail. If the ring is full
         * (space drained to 0, head not advancing) the flush cannot be
         * emitted — bailing here breaks the USER_INTERRUPT -> IRQ -> kick
         * loop that otherwise spins forever at tail=16320 with the CPU
         * pegged (dmesg: "flush emit failed" every ~1.2ms). */
        IODebug("kickCommandSet2: flush emit failed — SKIP submit "
                "(head=%u tail=%u space=%u)",
                ring->head, ring->tail, ring->space);
        return;
    }
    if (!ringEmitNOOP(ring)) {
        IODebug("kickCommandSet2: NOOP emit failed — SKIP submit (space=%u)", ring->space);
        return;
    }
    /* Drain the pending batch queue in FIFO order: one BB_START per entry,
     * emitted BEFORE USER_INTERRUPT so the IRQ fires only after the last
     * batch has run and returned (MI_BATCH_BUFFER_END → ring at
     * USER_INT) — completion signal, i915 breadcrumb-after-bb_start parity.
     * Each queued batch is a separate BB_START; the ring executes them
     * sequentially (batch N's END returns to ring at BB_START N+1). */
    uint32_t emitted = 0;
    while (ring->pendingCount > 0) {
        uint32_t queueIdx = ring->pendingHead;
        MyIntelRing::PendingBatch *pb = &ring->pendingQueue[queueIdx];
        if (pb->ggtt == 0) {
            IODebug("kickCommandSet2: SKIP — slot %u empty (count=%u)", queueIdx, ring->pendingCount);
            ring->pendingHead = (queueIdx + 1) % RING_PENDING_MAX;
            ring->pendingCount--;
            continue;
        }
        IODebug("kickCommandSet2: BB_START → batch ggtt=0x%X taskType=%u packet=0x%llX", pb->ggtt, pb->taskType,
                (unsigned long long)pb->packetData);
        /* Raw client batches jump into the caller's own stream (already in the
         * ring PPGTT) with MI_ARB_CHECK in front; every other task type keeps
         * the proven kernel-batch emitter unchanged. */
        const bool rawBatch = (pb->taskType == kMyIntelTaskTypeRawBatch);
        const bool emittedOk = rawBatch ? ringEmitRawBatchStartSeqno(ring, pb->ggtt, pb->seqno)
                                        : ringEmitBatchStartSeqno(ring, pb->ggtt, pb->seqno);
        if (!emittedOk) {
            IODebug("kickCommandSet2: BB_START emit failed — submit partial (space=%u)", ring->space);
            ringSubmit(ring, fRingCallbacks);
            return;
        }
        /* Remember where this batch ended in the ring: once its fence word
         * lands, that postfix is provably consumed and its space reclaimable
         * (i915 request retire → ring->head = postfix). */
        if (ring == fRingBCS && pb->slot < kMyIntelBcsPoolSize)
            fBcsSlotPostfix[pb->slot] = ring->tail;
        pb->ggtt = 0;
        pb->taskType = 0;
        pb->packetData = 0;
        pb->seqno = 0;
        pb->slot = kMyIntelBcsPoolSize;
        ring->pendingHead = (queueIdx + 1) % RING_PENDING_MAX;
        ring->pendingCount--;
        emitted++;
    }
    if (!ringEmitUserInterrupt(ring)) {
        IODebug("kickCommandSet2: USER_INTERRUPT emit failed — submit partial (space=%u)", ring->space);
        ringSubmit(ring, fRingCallbacks);
        return;
    }

    ringSubmit(ring, fRingCallbacks);
    ring->workPending = false; /* work handed to HW; idle until next queue */
    IODebug("kickCommandSet2: submitted (head=%u tail=%u) — ELSP kicked", ring->head, ring->tail);
}

struct InFlightBatch {
    MyIntelGEMBuffer *buf;
    uint32_t seqno;
    bool inUse;
};

static const uint32_t kMaxInFlightBatches = 32;
static InFlightBatch gInFlightBatches[kMaxInFlightBatches];
static uint32_t gNextSeqno = 1;

static MyIntelGEMBuffer *allocAndBuildBatchBuffer(MyIntelGPU *self, MyIntelRing *ring, uint32_t taskType,
                                                  uint64_t packetData, uint32_t *gsm, uint64_t apertureSize,
                                                  uint64_t apertureVA, uint32_t gttTotal, uint32_t clientGgttOffset) {
    const uint32_t kBatchSize = 64 * 1024;
    MyIntelGEMBuffer *buf =
        gemBufferCreate(kBatchSize, GEM_FLAG_CPU_READ | GEM_FLAG_CPU_WRITE, gsm, gttTotal, (void *)apertureVA,
                        apertureSize, &MyIntelGPU::ggttInvalidateTrampoline, self);
    if (!buf) {
        IODebug("allocAndBuildBatchBuffer: gemBufferCreate failed");
        return NULL;
    }

    uint32_t *cmd = (uint32_t *)buf->cpuAddr;
    if (!cmd) {
        IODebug("allocAndBuildBatchBuffer: buf->cpuAddr is NULL");
        gemBufferDestroy(buf, gsm, &MyIntelGPU::ggttInvalidateTrampoline, self);
        return NULL;
    }

    uint32_t dwCount = 0;
    uint32_t storeAddr = clientGgttOffset ? (clientGgttOffset + 0x100) : (buf->ggttOffset + 0x100);
    uint32_t regAddr = clientGgttOffset ? (clientGgttOffset + 0x108) : (buf->ggttOffset + 0x108);

    switch (taskType) {
    case kMyIntelTaskTypeWriteMagic: {
        uint64_t sdiMagic = packetData ? packetData : 0x12345678DEADBEEFULL;
        cmd[0] = 0x10200003;
        cmd[1] = storeAddr;
        cmd[2] = 0;
        cmd[3] = (uint32_t)(sdiMagic & 0xFFFFFFFFULL);
        cmd[4] = (uint32_t)(sdiMagic >> 32);
        cmd[5] = 0x00000000;
        cmd[6] = 0x11000001;
        cmd[7] = 0x00002600;
        cmd[8] = 0xCAFEBABE;
        cmd[9] = 0x12000002;
        cmd[10] = 0x00002600;
        cmd[11] = regAddr;
        cmd[12] = 0;
        cmd[13] = 0x05000000;
        cmd[14] = 0x00000000;
        cmd[15] = 0x00000000;
        dwCount = 16;
        IODebug("allocAndBuildBatchBuffer: magic store=%X reg=%X cli=%X", storeAddr, regAddr, clientGgttOffset);
        break;
    }
    case kMyIntelTaskTypeBcsBlit: {
        uint32_t dstAddr =
            clientGgttOffset ? (clientGgttOffset + GEM_PAGE_SIZE) : (uint32_t)(packetData & 0xFFFFFFFFULL);
        if (dstAddr == 0) {
            IODebug("allocAndBuildBatchBuffer: BcsBlit needs dstAddr in packetData");
            gemBufferDestroy(buf, gsm, &MyIntelGPU::ggttInvalidateTrampoline, self);
            return NULL;
        }
        dwCount = emitBcsBlitCopy(cmd, dstAddr, clientGgttOffset, GEM_PAGE_SIZE);
        break;
    }
    case kMyIntelTaskTypeMiMath: {
        uint32_t opA = (uint32_t)(packetData & 0xFFFFFFFFULL);
        uint32_t opB = (uint32_t)(packetData >> 32);
        if (packetData == 0) {
            opA = 0xCAFEBABE;
            opB = 1;
        }
        dwCount = emitMiMathProof(cmd, clientGgttOffset + 0x108, opA, opB);
        break;
    }
    case kMyIntelTaskTypePipeControl: {
        uint32_t magic = (uint32_t)(packetData & 0xFFFFFFFFULL);
        if (magic == 0)
            magic = 0xCAFEBABE;
        dwCount = emitPipeControlFlush(cmd, clientGgttOffset + 0x100, magic);
        break;
    }
    case kMyIntelTaskTypeBreadcrumb: {
        uint32_t seqno = (uint32_t)(packetData & 0xFFFFFFFFULL);
        if (seqno == 0)
            seqno = 0xBEEF0001;
        uint32_t crumbGtt = ring->hwspGgtt ? ring->hwspGgtt : clientGgttOffset;
        dwCount = emitBreadcrumbSeqno(cmd, crumbGtt, seqno);
        break;
    }
    case kMyIntelTaskTypeRcsFenceStore: {
        uint32_t fenceGtt = (uint32_t)(packetData & 0xFFFFFFFFULL);
        uint32_t magic = (uint32_t)(packetData >> 32);
        if (fenceGtt == 0) {
            IODebug("allocAndBuildBatchBuffer: RcsFenceStore needs fence address");
            gemBufferDestroy(buf, gsm, &MyIntelGPU::ggttInvalidateTrampoline, self);
            return NULL;
        }
        cmd[0] = MI_STORE_DWORD_IMM_GEN4;
        cmd[1] = fenceGtt;
        cmd[2] = 0;
        cmd[3] = magic;
        cmd[4] = MI_BATCH_BUFFER_END;
        cmd[5] = MI_NOOP;
        dwCount = 6;
        IODebug("allocAndBuildBatchBuffer: RCS fence store=%X magic=%08X", fenceGtt, magic);
        break;
    }
    default:
        IODebug("allocAndBuildBatchBuffer: unknown taskType=%u", taskType);
        gemBufferDestroy(buf, gsm, &MyIntelGPU::ggttInvalidateTrampoline, self);
        return NULL;
    }

    if (dwCount == 0 || dwCount > (64 * 1024 / 4)) {
        IODebug("allocAndBuildBatchBuffer: invalid dwCount=%u", dwCount);
        gemBufferDestroy(buf, gsm, &MyIntelGPU::ggttInvalidateTrampoline, self);
        return NULL;
    }

    IODebug("allocAndBuildBatchBuffer: taskType=%u dwCount=%u ggtt=0x%X", taskType, dwCount, buf->ggttOffset);
    return buf;
}

static uint32_t registerInFlightBatch(MyIntelGEMBuffer *buf, uint32_t seqno) {
    for (uint32_t i = 0; i < kMaxInFlightBatches; i++) {
        if (!gInFlightBatches[i].inUse) {
            gInFlightBatches[i].buf = buf;
            gInFlightBatches[i].seqno = seqno;
            gInFlightBatches[i].inUse = true;
            return seqno;
        }
    }
    IODebug("registerInFlightBatch: table full (%u)", kMaxInFlightBatches);
    return 0;
}

static uint32_t nextCompletionSeqno(uint32_t taskType, uint64_t packetData) {
    if (taskType == kMyIntelTaskTypeBreadcrumb) {
        uint32_t seqno = (uint32_t)(packetData & 0xFFFFFFFFULL);
        if (seqno == 0)
            seqno = 0xBEEF0001;
        if (gNextSeqno <= seqno)
            gNextSeqno = seqno + 1;
        if (gNextSeqno == 0)
            gNextSeqno = 1;
        return seqno;
    }

    uint32_t seqno = gNextSeqno++;
    if (seqno == 0)
        seqno = 1;
    return seqno;
}

void MyIntelGPU::cleanupInFlightBatches(MyIntelRing *ring) {
    if (!ring || !ring->hwspGgtt || ring->pendingCount != 0)
        return;

    uint32_t *hwsp = (uint32_t *)ring->hwspVaddr;
    if (!hwsp)
        return;

    uint32_t completedSeqno = hwsp[HWS_SEQNO_DWORD];

    for (uint32_t i = 0; i < kMaxInFlightBatches; i++) {
        if (gInFlightBatches[i].inUse && gInFlightBatches[i].seqno <= completedSeqno) {
            IODebug("cleanupInFlightBatches: freeing seqno=%u ggtt=0x%X", gInFlightBatches[i].seqno,
                    gInFlightBatches[i].buf->ggttOffset);
            gemBufferDestroy(gInFlightBatches[i].buf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
            gInFlightBatches[i].inUse = false;
            gInFlightBatches[i].buf = NULL;
            gInFlightBatches[i].seqno = 0;
        }
    }
}

kern_return_t MyIntelGPU::submitClientTaskViaRing(uint32_t taskType, uint64_t packetData) {
    if (!fAccelInitialized || !fRingCallbacks) {
        IODebug("submitClientTaskViaR: SKIP (accel=%d cb=%p)", fAccelInitialized, fRingCallbacks);
        return kIOReturnNotReady;
    }

    MyIntelRing *ring = (taskType == kMyIntelTaskTypeBcsBlit) ? fRingBCS : fRingRCS;
    if (!ring || !ringIsInitialized(ring)) {
        IODebug("submitClientTask: SKIP ring init (type=%u)", taskType);
        return kIOReturnNotReady;
    }
    if (taskType >= kMyIntelTaskTypeCount) {
        IODebug("submitClientTaskViaR: SKIP (invalid taskType=%u)", taskType);
        return kIOReturnBadArgument;
    }
    IOLock *lock = getEngineLock();
    if (!lock) {
        IODebug("submitClientTask: SKIP no lock");
        return kIOReturnNotReady;
    }

    MyIntelGEMBuffer *buf = allocAndBuildBatchBuffer(this, ring, taskType, packetData, (uint32_t *)fGsm, fApertureSize,
                                                     *(uint64_t *)fApertureVA, fGttTotal, 0);
    if (!buf) {
        IODebug("submitClientTask: build batch failed (type=%u)", taskType);
        return kIOReturnError;
    }

    uint32_t seqno = nextCompletionSeqno(taskType, packetData);

    IOLockLock(lock);
    if (ring->pendingCount >= RING_PENDING_MAX) {
        /* Inline reclaim: drain the pending queue via kickRingLocked before
         * giving up. Re-check after — only Busy if still full. */
        kickRingLocked(ring);
        IODebug("submitClientTask: inline kick attempt: pendingCount=%u (was full)", ring->pendingCount);
        if (ring->pendingCount >= RING_PENDING_MAX) {
            IOLockUnlock(lock);
            IODebug("submitClientTask: queue FULL (%u) after inline kick", RING_PENDING_MAX);
            gemBufferDestroy(buf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
            return kIOReturnBusy;
        }
    }
    if (!lrcMapBatchPages(ring, buf->ggttOffset, buf->pagesPhys, buf->pages)) {
        IOLockUnlock(lock);
        IODebug("submitClientTask: lrcMap FAILED ggtt=%X pages=%u", buf->ggttOffset, buf->pages);
        gemBufferDestroy(buf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        return kIOReturnError;
    }

    registerInFlightBatch(buf, seqno);

    uint32_t slot = (ring->pendingHead + ring->pendingCount) % RING_PENDING_MAX;
    ring->pendingQueue[slot].ggtt = buf->ggttOffset;
    ring->pendingQueue[slot].taskType = taskType;
    ring->pendingQueue[slot].packetData = packetData;
    ring->pendingQueue[slot].seqno = (taskType == kMyIntelTaskTypeBreadcrumb) ? 0 : seqno;
    ring->pendingQueue[slot].slot = kMyIntelBcsPoolSize; /* not a BCS pool batch */
    ring->pendingCount++;
    ring->workPending = true;
    IOLockUnlock(lock);

    kickCommandSet2();
    if (fKickPending) {
        IODebug("submitClientTaskViaR: retrying pending kick");
        kickCommandSet2();
    }

    IODebug("submitClientTask: queued type=%u seq=%u ggtt=%X", taskType, seqno, buf->ggttOffset);
    return kIOReturnSuccess;
}

static const uint32_t kMyIntelMilestoneBBatchBytes = 256u * 1024u;
static const uint32_t kMyIntelMilestoneBFenceDword = 2u; /* Milestone A stores a qword at dword 0..1 */

kern_return_t MyIntelGPU::rcsFenceEnsureLocked(void) {
    if (fRcsFenceBuf)
        return kIOReturnSuccess;
    if (!fRingRCS || !ringIsInitialized(fRingRCS))
        return kIOReturnNotReady;

    MyIntelGEMBuffer *buf = gemBufferCreate(0x1000u, GEM_FLAG_CPU_READ | GEM_FLAG_CPU_WRITE, (uint32_t *)fGsm,
                                            fGttTotal, (void *)fApertureVA, fApertureSize,
                                            &MyIntelGPU::ggttInvalidateTrampoline, this);
    if (!buf) {
        IODebug("rcsFenceEnsureLocked: gemBufferCreate failed");
        return kIOReturnNoMemory;
    }
    if (!buf->cpuAddr || !lrcMapBatchPages(fRingRCS, buf->ggttOffset, buf->pagesPhys, buf->pages)) {
        gemBufferDestroy(buf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        IODebug("rcsFenceEnsureLocked: PPGTT map failed ggtt=%X", buf->ggttOffset);
        return kIOReturnError;
    }
    memset(buf->cpuAddr, 0, 0x1000u);
    clflushRange(buf->cpuAddr, 0x1000u);
    fRcsFenceBuf = buf;
    return kIOReturnSuccess;
}

kern_return_t MyIntelGPU::milestoneBEnsureLocked(void) {
    kern_return_t kr = rcsFenceEnsureLocked();
    if (kr != kIOReturnSuccess)
        return kr;
    if (!fRingRCS || !ringIsInitialized(fRingRCS))
        return kIOReturnNotReady;

    if (!fMilestoneBSurface) {
        fMilestoneBSurface = gemBufferCreate(MYINTEL_MB_MAX_BYTES, GEM_FLAG_CPU_READ | GEM_FLAG_CPU_WRITE,
                                             (uint32_t *)fGsm, fGttTotal, (void *)fApertureVA, fApertureSize,
                                             &MyIntelGPU::ggttInvalidateTrampoline, this);
        if (!fMilestoneBSurface || !fMilestoneBSurface->cpuAddr) {
            IODebug("milestoneBEnsureLocked: surface alloc failed");
            return kIOReturnNoMemory;
        }
        bzero(fMilestoneBSurface->cpuAddr, fMilestoneBSurface->size);
        clflushRange(fMilestoneBSurface->cpuAddr, fMilestoneBSurface->size);
        if (!lrcMapBatchPages(fRingRCS, fMilestoneBSurface->ggttOffset, fMilestoneBSurface->pagesPhys,
                              fMilestoneBSurface->pages)) {
            gemBufferDestroy(fMilestoneBSurface, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
            fMilestoneBSurface = NULL;
            IODebug("milestoneBEnsureLocked: surface PPGTT map failed");
            return kIOReturnError;
        }
    }

    if (!fMilestoneBCopy) {
        fMilestoneBCopy = gemBufferCreate(MYINTEL_MB_MAX_BYTES, GEM_FLAG_CPU_READ | GEM_FLAG_CPU_WRITE,
                                          (uint32_t *)fGsm, fGttTotal, (void *)fApertureVA, fApertureSize,
                                          &MyIntelGPU::ggttInvalidateTrampoline, this);
        if (!fMilestoneBCopy || !fMilestoneBCopy->cpuAddr) {
            IODebug("milestoneBEnsureLocked: copy alloc failed");
            return kIOReturnNoMemory;
        }
        bzero(fMilestoneBCopy->cpuAddr, fMilestoneBCopy->size);
        clflushRange(fMilestoneBCopy->cpuAddr, fMilestoneBCopy->size);
    }

    if (!fMilestoneBBatch) {
        fMilestoneBBatch = gemBufferCreate(kMyIntelMilestoneBBatchBytes, GEM_FLAG_CPU_READ | GEM_FLAG_CPU_WRITE,
                                           (uint32_t *)fGsm, fGttTotal, (void *)fApertureVA, fApertureSize,
                                           &MyIntelGPU::ggttInvalidateTrampoline, this);
        if (!fMilestoneBBatch || !fMilestoneBBatch->cpuAddr) {
            IODebug("milestoneBEnsureLocked: batch alloc failed");
            return kIOReturnNoMemory;
        }
        bzero(fMilestoneBBatch->cpuAddr, fMilestoneBBatch->size);
        clflushRange(fMilestoneBBatch->cpuAddr, fMilestoneBBatch->size);
        if (!lrcMapBatchPages(fRingRCS, fMilestoneBBatch->ggttOffset, fMilestoneBBatch->pagesPhys,
                              fMilestoneBBatch->pages)) {
            gemBufferDestroy(fMilestoneBBatch, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
            fMilestoneBBatch = NULL;
            IODebug("milestoneBEnsureLocked: batch PPGTT map failed");
            return kIOReturnError;
        }
    }

    return kIOReturnSuccess;
}

kern_return_t MyIntelGPU::submitRcsFenceStore(uint32_t magic, uint32_t timeoutMs, uint32_t *observed) {
    if (!observed)
        return kIOReturnBadArgument;
    *observed = 0;

    if (!fAccelInitialized || !fRingCallbacks || !fRingRCS || !ringIsInitialized(fRingRCS))
        return kIOReturnNotReady;

    IOLock *lock = getEngineLock();
    if (!lock)
        return kIOReturnNotReady;

    if (!fRcsFenceBuf) {
        IOLockLock(lock);
        kern_return_t fenceKr = rcsFenceEnsureLocked();
        IOLockUnlock(lock);
        if (fenceKr != kIOReturnSuccess)
            return fenceKr;
    }

    volatile uint32_t *slot = (volatile uint32_t *)fRcsFenceBuf->cpuAddr;
    if (!slot)
        return kIOReturnNotReady;
    *slot = 0;
    clflushRange((void *)slot, sizeof(uint32_t));

    const uint64_t packet = ((uint64_t)magic << 32) | (uint64_t)fRcsFenceBuf->ggttOffset;
    kern_return_t kr = submitClientTaskViaRing(kMyIntelTaskTypeRcsFenceStore, packet);
    if (kr != kIOReturnSuccess) {
        IODebug("submitRcsFenceStore: submit failed 0x%X", kr);
        return kr;
    }

    const uint32_t timeout = timeoutMs ? timeoutMs : 2000u;
    for (uint32_t i = 0; i < timeout; i++) {
        __sync_synchronize();
        uint32_t got = *slot;
        if (got == magic) {
            *observed = got;
            return kIOReturnSuccess;
        }
        IOSleep(1);
    }

    __sync_synchronize();
    *observed = *slot;
    IODebug("submitRcsFenceStore: timeout magic=%08X observed=%08X", magic, *observed);
    return kIOReturnSuccess;
}

kern_return_t MyIntelGPU::submitRcsFill(const MyIntelMilestoneBParams &params, MyIntelMilestoneBResult *result) {
    if (!result)
        return kIOReturnBadArgument;
    bzero(result, sizeof(*result));
    result->width = params.width;
    result->height = params.height;

    if (params.width == 0 || params.height == 0 || params.width > MYINTEL_MB_MAX_DIM ||
        params.height > MYINTEL_MB_MAX_DIM)
        return kIOReturnBadArgument;
    if (params.pattern > MYINTEL_MB_PATTERN_GRADIENT)
        return kIOReturnBadArgument;
    if (params.flags & ~MYINTEL_MB_FLAG_BCS_COPY)
        return kIOReturnBadArgument;

    const uint32_t bytes = params.width * params.height * 4u;
    result->surfaceBytes = bytes;

    if (!fAccelInitialized || !fRingCallbacks || !fRingRCS || !ringIsInitialized(fRingRCS))
        return kIOReturnNotReady;

    IOLock *lock = getEngineLock();
    if (!lock)
        return kIOReturnNotReady;

    if (!__sync_bool_compare_and_swap(&fMilestoneBBusy, 0, 1))
        return kIOReturnBusy;

    kern_return_t kr = kIOReturnSuccess;
    IOLockLock(lock);
    kr = milestoneBEnsureLocked();
    IOLockUnlock(lock);
    if (kr != kIOReturnSuccess) {
        fMilestoneBBusy = 0;
        return kr;
    }
    if (!fMilestoneBBatch || !fMilestoneBSurface || !fMilestoneBCopy || !fRcsFenceBuf ||
        !fRingRCS->hwspVaddr) {
        fMilestoneBBusy = 0;
        return kIOReturnNotReady;
    }

    const uint32_t timeout = params.timeoutMs ? params.timeoutMs : 2000u;
    if (fMilestoneBLastSeqno) {
        bool retired = false;
        for (uint32_t i = 0; i < timeout; i++) {
            const uint32_t done = fRingRCS->hwspVaddr[HWS_SEQNO_DWORD];
            if ((int32_t)(done - fMilestoneBLastSeqno) >= 0) {
                retired = true;
                break;
            }
            IOSleep(1);
        }
        if (!retired) {
            IODebug("submitRcsFill: prior batch seqno=%u still in flight", fMilestoneBLastSeqno);
            fMilestoneBBusy = 0;
            return kIOReturnTimeout;
        }
    }

    uint32_t *cmd = (uint32_t *)fMilestoneBBatch->cpuAddr;
    const uint64_t surfaceBase = (uint64_t)fMilestoneBSurface->ggttOffset;
    const uint32_t pixels = params.width * params.height;
    uint32_t dw = 0;

    for (uint32_t i = 0; i + 1 < pixels; i += 2u) {
        const uint32_t y0 = i / params.width;
        const uint32_t x0 = i % params.width;
        const uint32_t j = i + 1u;
        const uint32_t y1 = j / params.width;
        const uint32_t x1 = j % params.width;
        const uint32_t p0 = myintel_mb_pixel(params.pattern, x0, y0, params.width, params.height, params.color0,
                                             params.color1);
        const uint32_t p1 = myintel_mb_pixel(params.pattern, x1, y1, params.width, params.height, params.color0,
                                             params.color1);
        cmd[dw++] = MI_STORE_QWORD_IMM;
        cmd[dw++] = (uint32_t)(surfaceBase + (uint64_t)i * 4u);
        cmd[dw++] = 0;
        cmd[dw++] = p0;
        cmd[dw++] = p1;
    }
    if (pixels & 1u) {
        const uint32_t i = pixels - 1u;
        cmd[dw++] = MI_STORE_DWORD_IMM_GEN4;
        cmd[dw++] = (uint32_t)(surfaceBase + (uint64_t)i * 4u);
        cmd[dw++] = 0;
        cmd[dw++] = myintel_mb_pixel(params.pattern, i % params.width, i / params.width, params.width, params.height,
                                     params.color0, params.color1);
    }

    volatile uint32_t *fenceSlot =
        (volatile uint32_t *)((uint8_t *)fRcsFenceBuf->cpuAddr + kMyIntelMilestoneBFenceDword * 4u);
    const uint32_t fenceAddr = fRcsFenceBuf->ggttOffset + kMyIntelMilestoneBFenceDword * 4u;
    const uint32_t magic = params.fenceMagic ? params.fenceMagic : MYINTEL_MB_MAGIC;
    *fenceSlot = 0;
    clflushRange((void *)fenceSlot, sizeof(uint32_t));

    dw += emitPipeControlFlush(&cmd[dw], fenceAddr, magic);
    if (dw == 0 || dw > (kMyIntelMilestoneBBatchBytes / 4u)) {
        IODebug("submitRcsFill: batch overflow dwords=%u", dw);
        fMilestoneBBusy = 0;
        return kIOReturnError;
    }
    clflushRange(fMilestoneBBatch->cpuAddr, dw * 4u);

    memset(fMilestoneBSurface->cpuAddr, 0xA5, bytes);
    clflushRange(fMilestoneBSurface->cpuAddr, bytes);

    const uint32_t seqno = nextCompletionSeqno(kMyIntelTaskTypeRcsFill, 0);
    IOLockLock(lock);
    if (fRingRCS->pendingCount >= RING_PENDING_MAX) {
        kickRingLocked(fRingRCS);
        if (fRingRCS->pendingCount >= RING_PENDING_MAX) {
            IOLockUnlock(lock);
            IODebug("submitRcsFill: queue full type=%u", kMyIntelTaskTypeRcsFill);
            fMilestoneBBusy = 0;
            return kIOReturnBusy;
        }
    }
    const uint32_t slot = (fRingRCS->pendingHead + fRingRCS->pendingCount) % RING_PENDING_MAX;
    fRingRCS->pendingQueue[slot].ggtt = fMilestoneBBatch->ggttOffset;
    fRingRCS->pendingQueue[slot].taskType = kMyIntelTaskTypeRcsFill;
    fRingRCS->pendingQueue[slot].packetData = 0;
    fRingRCS->pendingQueue[slot].seqno = seqno;
    fRingRCS->pendingQueue[slot].slot = kMyIntelBcsPoolSize; /* not a BCS pool batch */
    fRingRCS->pendingCount++;
    fRingRCS->workPending = true;
    IOLockUnlock(lock);

    kickCommandSet2();
    if (fKickPending)
        kickCommandSet2();

    fMilestoneBLastSeqno = seqno;
    IODebug("submitRcsFill: queued seq=%u ggtt=%X dw=%u", seqno, fMilestoneBBatch->ggttOffset, dw);

    bool observed = false;
    for (uint32_t i = 0; i < timeout; i++) {
        __sync_synchronize();
        const uint32_t got = *fenceSlot;
        result->fenceObserved = got;
        if (got == magic) {
            observed = true;
            break;
        }
        IOSleep(1);
    }
    if (!observed) {
        IODebug("submitRcsFill: fence timeout magic=%08X observed=%08X", magic, result->fenceObserved);
        fMilestoneBBusy = 0;
        return kIOReturnSuccess;
    }

    result->flags |= MYINTEL_MB_RESULT_SURFACE_READY;
    clflushRange(fMilestoneBSurface->cpuAddr, bytes);
    result->checksum = myintel_mb_checksum(fMilestoneBSurface->cpuAddr, bytes);

    if (!(params.flags & MYINTEL_MB_FLAG_BCS_COPY)) {
        fMilestoneBBusy = 0;
        return kIOReturnSuccess;
    }

    bool retired = false;
    for (uint32_t i = 0; i < timeout; i++) {
        const uint32_t done = fRingRCS->hwspVaddr[HWS_SEQNO_DWORD];
        if ((int32_t)(done - seqno) >= 0) {
            retired = true;
            break;
        }
        IOSleep(1);
    }
    if (!retired) {
        IODebug("submitRcsFill: RCS seqno=%u not retired before BCS copy", seqno);
        fMilestoneBBusy = 0;
        return kIOReturnSuccess;
    }

    memset(fMilestoneBCopy->cpuAddr, 0x5A, bytes);
    clflushRange(fMilestoneBCopy->cpuAddr, bytes);

    uint32_t bcsSlot = 0;
    uint32_t bcsSeqno = 0;
    kern_return_t ckr = submitBcsRectCopy(fMilestoneBSurface, fMilestoneBCopy, 0, 0, 0, 0, params.width, params.height,
                                          params.width * 4u, &bcsSlot, &bcsSeqno);
    if (ckr == kIOReturnSuccess && fBcsFenceBuf) {
        volatile uint32_t *bcsFence = (volatile uint32_t *)((uint8_t *)fBcsFenceBuf->cpuAddr + bcsSlot * 4u);
        bool bcsDone = false;
        for (uint32_t i = 0; i < timeout; i++) {
            __sync_synchronize();
            if (*bcsFence == bcsSeqno) {
                bcsDone = true;
                break;
            }
            IOSleep(1);
        }
        if (bcsDone) {
            clflushRange(fMilestoneBCopy->cpuAddr, bytes);
            result->copyBytes = bytes;
            result->copyChecksum = myintel_mb_checksum(fMilestoneBCopy->cpuAddr, bytes);
            result->flags |= MYINTEL_MB_RESULT_BCS_DONE;
        } else {
            IODebug("submitRcsFill: BCS fence timeout slot=%u seq=%u", bcsSlot, bcsSeqno);
        }
    } else {
        IODebug("submitRcsFill: BCS copy failed 0x%X", ckr);
    }

    fMilestoneBBusy = 0;
    return kIOReturnSuccess;
}

IOMemoryDescriptor *MyIntelGPU::createMilestoneBDescriptor(uint32_t memoryType) {
    MyIntelGEMBuffer *buf = NULL;
    if (memoryType == MYINTEL_MB_MEMORY_TYPE_SURFACE)
        buf = fMilestoneBSurface;
    else if (memoryType == MYINTEL_MB_MEMORY_TYPE_COPY)
        buf = fMilestoneBCopy;
    if (!buf || !buf->cpuAddr || !buf->size)
        return NULL;

    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)buf->cpuAddr,
                                                                  (mach_vm_size_t)buf->size, kIODirectionInOut,
                                                                  kernel_task);
    if (!md)
        return NULL;
    if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        md->release();
        return NULL;
    }
    return md;
}

kern_return_t MyIntelGPU::submitClientTaskViaRing(void *batchBuffer, uint32_t taskType, uint64_t packetData,
                                                  MyIntelGEMBuffer **aux, uint32_t auxCount) {
    if (!fAccelInitialized || !fRingCallbacks) {
        IODebug("submitClientTaskViaRing(legacy): SKIP (accel=%d cb=%p)", fAccelInitialized, fRingCallbacks);
        return kIOReturnNotReady;
    }
    MyIntelRing *ring = (taskType == kMyIntelTaskTypeBcsBlit) ? fRingBCS : fRingRCS;
    if (!ring || !ringIsInitialized(ring)) {
        IODebug("submitClientTask(legacy): SKIP ring init (type=%u)", taskType);
        return kIOReturnNotReady;
    }
    if (taskType >= kMyIntelTaskTypeCount) {
        IODebug("submitClientTask(legacy): SKIP bad type=%u", taskType);
        return kIOReturnBadArgument;
    }
    IOLock *lock = getEngineLock();
    if (!lock) {
        IODebug("submitClientTask(legacy): SKIP no lock");
        return kIOReturnNotReady;
    }

    MyIntelGEMBuffer *clientBuf = (MyIntelGEMBuffer *)batchBuffer;
    if (!clientBuf || clientBuf->magic != GEM_BUFFER_MAGIC) {
        IODebug("submitClientTask(legacy): SKIP bad batch");
        return kIOReturnBadArgument;
    }
    if (clientBuf->pages == 0 || clientBuf->pagesPhys == NULL) {
        IODebug("submitClientTask(legacy): SKIP no phys backing");
        return kIOReturnNotReady;
    }

    /* Raw client batch (selector 29): no kernel batch at all. The ring jumps
     * straight into the caller's stream at packetData (byte offset), which the
     * caller must terminate with MI_BATCH_BUFFER_END. */
    const bool rawBatch = (taskType == kMyIntelTaskTypeRawBatch);
    MyIntelGEMBuffer *cmdBuf = NULL;
    if (rawBatch) {
        cmdBuf = clientBuf;
    } else {
        cmdBuf = allocAndBuildBatchBuffer(this, ring, taskType, packetData, (uint32_t *)fGsm, fApertureSize,
                                          *(uint64_t *)fApertureVA, fGttTotal, clientBuf->ggttOffset);
        if (!cmdBuf) {
            IODebug("submitClientTask(legacy): build batch failed (type=%u)", taskType);
            return kIOReturnError;
        }
    }

    uint32_t seqno = nextCompletionSeqno(taskType, packetData);

    IOLockLock(lock);
    if (ring->pendingCount >= RING_PENDING_MAX) {
        /* Inline reclaim: drain the pending queue via kickRingLocked before
         * giving up. Re-check after — only Busy if still full. */
        kickRingLocked(ring);
        IODebug("submitClientTask(legacy): inline kick attempt: pendingCount=%u (was full)", ring->pendingCount);
        if (ring->pendingCount >= RING_PENDING_MAX) {
            IOLockUnlock(lock);
            IODebug("submitClientTask(legacy): queue FULL (%u) after inline kick", RING_PENDING_MAX);
            if (!rawBatch)
                gemBufferDestroy(cmdBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
            return kIOReturnBusy;
        }
    }
    if (!lrcMapBatchPages(ring, cmdBuf->ggttOffset, cmdBuf->pagesPhys, cmdBuf->pages)) {
        IOLockUnlock(lock);
        IODebug("submitClientTask(legacy): lrcMap FAILED ggtt=%X pages=%u", cmdBuf->ggttOffset, cmdBuf->pages);
        if (!rawBatch)
            gemBufferDestroy(cmdBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        return kIOReturnError;
    }

    /* FIX (F8/F9 magic never visible): the batch runs in the ring's PPGTT;
     * clientBuf was only in global GGTT, so its identity-VA store target had
     * no PTE and the write was silently dropped. Map it into the same PPGTT.
     * (Raw batches are the client buffer itself and every buffer they
     * dereference arrives in @p aux, mapped below.) */
    if (!rawBatch && !lrcMapBatchPages(ring, clientBuf->ggttOffset, clientBuf->pagesPhys, clientBuf->pages)) {
        IOLockUnlock(lock);
        IODebug("submitClientTask(legacy): PPGTT map FAILED ggtt=%X pages=%u", clientBuf->ggttOffset, clientBuf->pages);
        gemBufferDestroy(cmdBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        return kIOReturnError;
    }

    /* Auxiliary buffers (surface state, dynamic state, shaders, vertex data):
     * identity-mapped like the batch, so the addresses encoded in the stream
     * resolve unchanged. Re-mapping an already mapped VA rewrites the same PTE
     * (no alias), so duplicates are harmless. */
    for (uint32_t i = 0; i < auxCount; i++) {
        MyIntelGEMBuffer *a = aux[i];
        if (!a)
            continue;
        if (a->magic != GEM_BUFFER_MAGIC || a->pages == 0 || a->pagesPhys == NULL ||
            !lrcMapBatchPages(ring, a->ggttOffset, a->pagesPhys, a->pages)) {
            IOLockUnlock(lock);
            IODebug("submitClientTask(legacy): aux %u PPGTT map FAILED", i);
            if (!rawBatch)
                gemBufferDestroy(cmdBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
            return kIOReturnError;
        }
    }

    /* Fresh PTEs are WB stores (flushed by lrcMapBatchPages) but the TLB can
     * still hold the previous translation of a recycled VA: invalidate the
     * Gen12 GT TLB before the engine walks the tables. Only the raw path pays
     * this (per submit); the proven kernel-batch path keeps its old cost. */
    if (rawBatch)
        gtInvalidateTlbFull();

    IODebug("submitClientTask(legacy): mapped PPGTT ggtt=%X pages=%u raw=%d aux=%u", clientBuf->ggttOffset,
            clientBuf->pages, (int)rawBatch, auxCount);

    /* The client owns cmdBuf in the raw case; the in-flight table frees its
     * entries with gemBufferDestroy(), so only kernel batches may enter it. */
    if (!rawBatch)
        registerInFlightBatch(cmdBuf, seqno);

    uint32_t slot = (ring->pendingHead + ring->pendingCount) % RING_PENDING_MAX;
    /* Raw: jump into the caller's stream at its byte offset (identity VA). */
    ring->pendingQueue[slot].ggtt = cmdBuf->ggttOffset + (rawBatch ? (uint32_t)packetData : 0);
    ring->pendingQueue[slot].taskType = taskType;
    ring->pendingQueue[slot].packetData = packetData;
    ring->pendingQueue[slot].seqno = (taskType == kMyIntelTaskTypeBreadcrumb) ? 0 : seqno;
    ring->pendingQueue[slot].slot = kMyIntelBcsPoolSize; /* not a BCS pool batch */
    ring->pendingCount++;
    ring->workPending = true;
    IOLockUnlock(lock);

    kickCommandSet2();
    if (fKickPending) {
        IODebug("submitClientTaskViaRing(legacy): retrying pending kick");
        kickCommandSet2();
    }

    IODebug("submitClientTask(legacy): queued type=%u seq=%u cmd=%X cli=%X", taskType, seqno, cmdBuf->ggttOffset,
            clientBuf->ggttOffset);
    return kIOReturnSuccess;
}

bool MyIntelGPU::bcsFenceEnsureLocked(void) {
    if (fBcsFenceBuf)
        return true;

    MyIntelGEMBuffer *buf =
        gemBufferCreate(0x1000u, GEM_FLAG_CPU_READ | GEM_FLAG_CPU_WRITE, (uint32_t *)fGsm, fGttTotal,
                        (void *)fApertureVA, fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, this);
    if (!buf)
        return false;
    if (!lrcMapBatchPages(fRingBCS, buf->ggttOffset, buf->pagesPhys, buf->pages)) {
        gemBufferDestroy(buf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        return false;
    }
    memset(buf->cpuAddr, 0, 0x1000u);
    clflushRange(buf->cpuAddr, 0x1000u);
    fBcsFenceBuf = buf;
    fBcsSeqno = 0;
    for (uint32_t i = 0; i < kMyIntelBcsPoolSize; i++)
        fBcsSlotSeqno[i] = 0;
    return true;
}

bool MyIntelGPU::bcsSlotCompleteLocked(uint32_t idx) {
    if (idx >= kMyIntelBcsPoolSize || !fBcsFenceBuf || !fBcsFenceBuf->cpuAddr)
        return false;
    uint32_t want = fBcsSlotSeqno[idx];
    if (want == 0)
        return true;
    __sync_synchronize();
    uint32_t got = *(volatile uint32_t *)((uint8_t *)fBcsFenceBuf->cpuAddr + idx * 4u);
    return got == want;
}

void MyIntelGPU::bcsReleaseSlotLocked(uint32_t idx) {
    if (idx >= kMyIntelBcsPoolSize)
        return;
    fBcsSlotSeqno[idx] = 0;
    fBcsSlotPostfix[idx] = 0;
    if (fBcsFenceBuf && fBcsFenceBuf->cpuAddr) {
        volatile uint32_t *slot = (volatile uint32_t *)((uint8_t *)fBcsFenceBuf->cpuAddr + idx * 4u);
        *slot = 0;
        clflushRange((void *)slot, 4u);
    }
}

/* Count fence-completed pool slots exactly once. The GPU writes the seqno into
 * the slot's dword when it retires a batch, so got==want is hard completion
 * evidence (not a ring-position guess). Caller holds the engine lock. */
/* One-shot engine snapshot taken the first time the BCS pool runs dry.
 * Discriminates the two failure modes that look identical from the counters:
 *   INSTDONE busy  → the engine is stuck INSIDE a batch (bad command/address)
 *   INSTDONE idle  → the batch never dispatched (context/port level)
 * Also dumps the LRC image cursors, which are HW-owned since we stopped
 * writing CTX_RING_HEAD from software. Caller holds the engine lock. */
void MyIntelGPU::dumpBcsEngineStateLocked(void) {
    if (fBcsStateDumped)
        return;
    fBcsStateDumped = true;

    const uint32_t base = fRingBCS ? fRingBCS->mmioBase : 0;
    IOLog("stuck %X %X %X %X\n", readReg32(base + RING_HEAD_REG_OFFSET),
          readReg32(base + RING_TAIL_REG_OFFSET), readReg32(base + RING_START_REG_OFFSET),
          readReg32(base + RING_CTL_REG_OFFSET));
    IOLog("stuck in=%X ps=%X esr=%X eir=%X peir=%X pehr=%X\n",
          readReg32(base + RING_INSTDONE_OFFSET), readReg32(base + RING_INSTPS_OFFSET), readReg32(base + RING_ESR_OFFSET),
          readReg32(base + RING_EIR_OFFSET), readReg32(base + RING_IPEIR_OFFSET), readReg32(base + RING_IPEHR_OFFSET));
    IOLog("stuck el=%X/%X sp=%X%X\n",
          readReg32(base + RING_EXECLIST_STATUS_LO_OFFSET), readReg32(base + RING_EXECLIST_STATUS_HI_OFFSET),
          readReg32(base + RING_EXECLIST_SQ_CONTENTS_OFFSET + 4), readReg32(base + RING_EXECLIST_SQ_CONTENTS_OFFSET));
    if (fRingBCS && fRingBCS->lrcVaddr) {
        const uint32_t *state = (const uint32_t *)((const uint8_t *)fRingBCS->lrcVaddr + LRC_STATE_OFFSET);
        IOLog("stuck lrc=%X/%X sw=%X/%X sp=%X p=%X %u/%llu\n",
              state[CTX_RING_HEAD], state[CTX_RING_TAIL], fRingBCS->head, fRingBCS->tail, fRingBCS->space,
              fRingBCS->pendingCount, fBcsSeqno, fBcsFenceCompleted);
    }
}

void MyIntelGPU::retireBcsSlotsLocked(void) {
    if (!fBcsFenceBuf || !fBcsFenceBuf->cpuAddr)
        return;
    for (uint32_t i = 0; i < fBcsBatchPoolCount; i++) {
        const uint32_t want = fBcsSlotSeqno[i];
        if (want == 0)
            continue;
        __sync_synchronize();
        const uint32_t got = *(volatile uint32_t *)((uint8_t *)fBcsFenceBuf->cpuAddr + i * 4u);
        if (got == want) {
            fBcsSlotSeqno[i] = 0;
            fBcsFenceCompleted++;
            /* NOTE: the ring head is NOT advanced from here. Slots are scanned in
             * index order, not execution order, so a later slot's postfix could
             * jump the head past batches HW has not fetched yet (that overwrites
             * queued commands → fences never land). The LRC image head is
             * HW-owned since we stopped writing CTX_RING_HEAD from software. */
            fBcsSlotPostfix[i] = 0;
        }
    }
    /* 5.0.464 idle mirror sync: when every submitted batch has retired
     * (seqno == completed && pendingCount == 0) the GPU has consumed the whole
     * ring, but LRC CTX_RING_HEAD can lag the tail by one cacheline (40 B
     * observed in m2_1080p60_soak). Closing that exact gap here (called under
     * the engine lock) restores ring space and makes SW head == SW tail with
     * no HW state write. Never runs while any batch is still in flight. */
    if (fRingBCS && fRingBCS->lrcInited && fBcsSeqno == fBcsFenceCompleted &&
        fRingBCS->pendingCount == 0 && fRingBCS->head != fRingBCS->tail) {
        fRingBCS->head = fRingBCS->tail;
        fRingBCS->space = (fRingBCS->size > RING_MIN_FREE_SPACE)
            ? (fRingBCS->size - RING_MIN_FREE_SPACE) : 0;
    }
}

/* S1-S5 ownership drain: called before ANY unmap of BCS-visible memory.
 * Invariant for "drained": the pending queue is empty, every pool slot is
 * retired, the HW-owned LRC head caught up with the software tail, and the
 * execlist port reports no active element. Bound is 100 ms + 20 ms per
 * outstanding batch, capped at 250 ms.
 * MUST NOT be called with the engine lock held: the wait sleeps between
 * checks and the IRQ path try-locks the same lock. */
IOReturn MyIntelGPU::drainBcsOwnership(void) {
    MyIntelRing *ring = fRingBCS;
    if (!ring || !ring->lrcInited || !ring->lrcVaddr || !fRingCallbacks)
        return kIOReturnSuccess; /* nothing was ever submitted */

    /* Snapshot what was in flight WHEN CALLED. Work submitted afterwards can
     * not touch the memory being unmapped (its mapping is still live until
     * this returns), so demanding a globally idle ring is both unnecessary
     * and unreachable while a producer keeps feeding it (measured: the bench
     * kept the pending queue non-empty, so every drain timed out and the
     * watchdog GDRST killed in-flight blits -> badSpritePx). */
    const uint32_t mask = ring->size - 1;
    const uint32_t tailAtEntry = ring->tail & mask;
    bool slotAtEntry[kMyIntelBcsPoolSize];
    uint32_t outstanding = 0;
    for (uint32_t i = 0; i < kMyIntelBcsPoolSize; i++) {
        slotAtEntry[i] = fBcsSlotSeqno[i] != 0;
        if (slotAtEntry[i])
            outstanding++;
    }
    if (outstanding == 0 && ((tailAtEntry - ring->head) & mask) == 0)
        return kIOReturnSuccess; /* nothing was outstanding */

    uint32_t boundMs = 100u + 20u * outstanding;
    if (boundMs > 250u)
        boundMs = 250u;

    /* x86_64 timebase is 1:1, so absolute-time ticks are nanoseconds. */
    const uint64_t deadline = mach_absolute_time() + (uint64_t)boundMs * 1000000ull;
    const uint32_t *state = (const uint32_t *)((const uint8_t *)ring->lrcVaddr + LRC_STATE_OFFSET);
    const uint32_t headAtEntry = ring->head;
    bool progressed = false;

    for (;;) {
        IOLock *lock = getEngineLock();
        if (lock) {
            IOLockLock(lock);
            retireBcsSlotsLocked();
            ringPollCompletion(ring);
            IOLockUnlock(lock);
        }
        bool slotsDone = true;
        for (uint32_t i = 0; i < kMyIntelBcsPoolSize; i++)
            if (slotAtEntry[i] && fBcsSlotSeqno[i]) {
                slotsDone = false;
                break;
            }
        /* Everything that was queued at entry has been consumed by the GPU. */
        const bool consumed = ((tailAtEntry - ring->head) & mask) == 0;
        if (ring->head != headAtEntry)
            progressed = true;
        if (slotsDone && consumed)
            return kIOReturnSuccess;

        if (mach_absolute_time() >= deadline) {
            const uint32_t hwHead = state[CTX_RING_HEAD] & mask;
            const uint32_t elStat =
                fRingCallbacks->readReg32(fRingCallbacks->context, ring->mmioBase + RING_EXECLIST_STATUS_LO_OFFSET);
            IOLog("drain TO %ums p=%u %X/%X snap=%X el=%X\n", boundMs, ring->pendingCount, hwHead, ring->tail & mask,
                  tailAtEntry, elStat);
            /* Only a ring that made NO progress at all is a hang worth a
             * GDRST; a slow-but-moving engine just gets quarantined. */
            if (!progressed)
                bcsWatchdogReset("drain no progress");
            return kIOReturnTimeout; /* fail closed: caller keeps the map slot */
        }
        IODelay(50);
    }
}

/* S4: clear a batch's PPGTT binding, invalidate the GT TLB and post the read
 * so no in-flight translation can hit the freed VA.
 *
 * Both rings are cleared: a buffer can be bound into RCS0 (raw client batch,
 * sel 29, or the legacy sel 3 path which maps clientBuf into RCS) as well as
 * BCS0 (blits). Clearing a PTE that was never set writes 0 -- harmless -- and
 * missing the RCS half would leave a stale translation pointing at a page
 * that the GGTT allocator is free to hand to the next client. */
bool MyIntelGPU::ppgttUnmapBatch(uint32_t ggttOffset, uint32_t pageCount) {
    if (pageCount == 0)
        return false;
    bool any = false;
    if (fRingBCS)
        any |= lrcUnmapBatchPages(fRingBCS, ggttOffset, pageCount);
    if (fRingRCS)
        any |= lrcUnmapBatchPages(fRingRCS, ggttOffset, pageCount);
    if (!any)
        return false;
    gtInvalidateTlbFull();
    (void)readReg32(GFX_FLSH_CNTL_GEN6);
    return true;
}

/* S5: a hung BCS is never silently "un-wedged". Dump the forensic state, run
 * one GDRST, then poison the outstanding fence words, return the pool slots
 * and rewind the ring bookkeeping so the next submit starts from a known
 * state instead of writing over commands the GPU never fetched. */
void MyIntelGPU::bcsWatchdogReset(const char *reason) {
    MyIntelRing *ring = fRingBCS;
    const uint32_t base = ring ? ring->mmioBase : 0;
    IOLog("wd %s in=%X esr=%X el=%X hw=%X/%X\n", reason ? reason : "hang",
          readReg32(base + RING_INSTDONE_OFFSET), readReg32(base + RING_ESR_OFFSET),
          readReg32(base + RING_EXECLIST_STATUS_LO_OFFSET), readReg32(base + RING_HEAD_REG_OFFSET),
          readReg32(base + RING_TAIL_REG_OFFSET));
    if (ring && ring->lrcVaddr) {
        const uint32_t *state = (const uint32_t *)((const uint8_t *)ring->lrcVaddr + LRC_STATE_OFFSET);
        IOLog("wd lrc=%X/%X sw=%X/%X p=%u\n", state[CTX_RING_HEAD], state[CTX_RING_TAIL], ring->head,
              ring->tail, ring->pendingCount);
    }

    /* S5/F3: the GDRST, the cursor rewrite and the slot poisoning must own the
     * engine lock for the whole sequence; a concurrent BCS submit or IRQ kick
     * otherwise sees torn head/tail. Try-lock: never block a caller that may
     * already hold it (if the lock is busy we abandon the reset, not the lock). */
    IOLock *lock = getEngineLock();
    if (lock && !IOTryLock(lock)) {
        IOLog("wd skip lock\n");
        return;
    }

    if (applyEngineResetWARC6Exit(fPCIDevice) == kIOReturnSuccess) {
        accelBCSReset();
        cancelBCSEngineReset();
    } else {
        cancelBCSEngineReset();
    }
    if (fBcsFenceBuf && fBcsFenceBuf->cpuAddr) {
        for (uint32_t i = 0; i < kMyIntelBcsPoolSize; i++) {
            if (!fBcsSlotSeqno[i])
                continue;
            volatile uint32_t *slot = (volatile uint32_t *)((uint8_t *)fBcsFenceBuf->cpuAddr + i * 4u);
            *slot = fBcsSlotSeqno[i]; /* poison: the reset discarded this batch */
            clflushRange((void *)slot, 4u);
            fBcsSlotSeqno[i] = 0;
            fBcsSlotPostfix[i] = 0;
        }
    }
    if (ring)
        ringResetSoftware(ring);
    if (lock)
        IOLockUnlock(lock);
}

uint64_t MyIntelGPU::getBcsSubmitted(void) const { return fBcsSeqno; }
uint64_t MyIntelGPU::getBcsCompleted(void) const { return fBcsFenceCompleted; }
uint32_t MyIntelGPU::getBcsLiteRestores(void) const { return fRingBCS ? fRingBCS->liteRestoreCount : 0; }
uint32_t MyIntelGPU::getBcsDropped(void) const { return fRingBCS ? fRingBCS->droppedSubmits : 0; }
uint32_t MyIntelGPU::getBcsPending(void) const { return fRingBCS ? fRingBCS->pendingCount : 0; }
uint64_t MyIntelGPU::getBcsRingDrained(void) const { return fRingBCS ? fRingBCS->completeSeq : 0; }
bool MyIntelGPU::isBcsRingInitialized(void) const { return fRingBCS != NULL && fRingBCS->lrcInited; }

void MyIntelGPU::refreshBcsTelemetry(void) {
    IOLock *lock = getEngineLock();
    if (lock)
        IOLockLock(lock);
    retireBcsSlotsLocked();
    if (fRingBCS)
        ringPollCompletion(fRingBCS);
    if (lock)
        IOLockUnlock(lock);
    publishBcsTelemetry();
}

/* BCS0 USER interrupt (IRQ workloop context): retire the pool fences and hand
 * the ring its space back so the pending queue drains. Try-lock only — a submit
 * path may hold the engine lock, and blocking here would stall the workloop
 * (same rule as kickCommandSet2). */
void MyIntelGPU::bcsCompletionIrq(void) {
    IOLock *lock = getEngineLock();
    if (!lock || !IOLockTryLock(lock))
        return;
    retireBcsSlotsLocked();
    if (fRingBCS) {
        ringPollCompletion(fRingBCS);
        if (fRingBCS->space >= 128u)
            kickRingLocked(fRingBCS);
        /* Nudge only an engine that is IDLE with unexecuted work, and only a
         * few times per head position. Re-posting while a context is active
         * reloads it mid-execution (FORCE_RESTORE) and silently loses the work
         * that was in flight: 256-round stress showed 3 lost fences with 119
         * re-posts. Progress resets the strike counter. */
        const uint32_t elStatus = readReg32(fRingBCS->mmioBase + RING_EXECLIST_STATUS_LO_OFFSET);
        if ((elStatus & EXECLIST_STATUS_ELEMENT_ACTIVE) == 0) {
            if (fRingBCS->head != fBcsNudgeHead) {
                fBcsNudgeHead = fRingBCS->head;
                fBcsNudgeStrikes = 0;
            } else if (fBcsNudgeStrikes < 3) {
                fBcsNudgeStrikes++;
                ringRepostDescriptor(fRingBCS, fRingCallbacks);
            }
        }
    }
    IOLockUnlock(lock);
}

/* BCS0* keys on the MyIntelGPU node (ioreg -rc MyIntelGPU -d 1). Only republishes
 * when a counter moved, so the ioctl path stays cheap. */
/* 2026-12-25: Live PerformanceStatistics for Stats.app / Activity Monitor.
 * Builds a fresh dict (refcount 1, caller-owned). No force-wake: clock is
 * read only when FORCEWAKE_ACK_GT shows GT already awake. Utilisation is
 * derived from ring submit-count deltas over a smoothed poll interval
 * (idle = 0%). An in-flight submission (seqno > completed) applies a 1%
 * floor so active work is visible even on very short polls. A delta window
 * accumulator ensures sub‑millisecond bursts are not missed: we keep the
 * last N submit‑count samples and compute a time‑weighted average so that
 * brief spikes contribute to the running average without causing jitter.
 *
 * Key design choices:
 *   • Smoothed delta = weighted average of last K dt/N pairs (K=4, exponential
 *     decay factor λ=0.3). This gives rapid response to real bursts while
 *     filtering high‑frequency noise.
 *   • Instant floor: if BCS is actively submitting (fBcsSeqno > fBcsFenceCompleted)
 *     any utilization component that is still 0 after smoothing is raised to 1.
 *   • Minimal poll interval: if dtNs < 100 µs we still advance the smoothed
 *     state so that active work is never "lost" — the counter simply keeps
 *   ticking forward.
 */
OSDictionary *MyIntelGPU::makePerformanceStatistics(void) const {
    uint32_t mhz = 0;
    uint64_t inUse = 0;
    uint64_t dev = 0, ren = 0, blit = 0;
    const uint64_t gemMax = (uint64_t)GEM_MAX_BUFFER_SIZE;

    /* In-use memory: PRESENT GGTT pages in identity window * 4K. */
    if (fGsm)
        inUse = (uint64_t)gemBufferUsedPages((const uint32_t *)fGsm, fGttTotal) * GEM_PAGE_SIZE;

    /* Ring submit counters (cumulative). */
    if (fRingRCS) { dev += fRingRCS->submitCount; ren += fRingRCS->submitCount; }
    if (fRingBCS) { dev += fRingBCS->submitCount; ren += fRingBCS->submitCount; blit = fRingBCS->submitCount; }
    if (fRingVCS) dev += fRingVCS->submitCount;
    if (fRingVCS2) dev += fRingVCS2->submitCount;

    /* GT core clock (no force-wake). */
    MyIntelGPU *self = const_cast<MyIntelGPU *>(this);
    const uint32_t ack = self->readReg32(FORCEWAKE_ACK_GT);
    if (ack != 0xFFFFFFFFU && (ack & 1U)) {
        const uint32_t rpstat = self->readReg32(GEN12_RPSTAT1);
        if (rpstat != 0xFFFFFFFFU)
            mhz = ((((rpstat & GEN12_CAGF_MASK) >> GEN12_CAGF_SHIFT) * 50U) + 1U) / 3U;
    }

    uint32_t utilDev = 0, utilRen = 0, utilBlit = 0;
    uint64_t nowNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
    /* Active work = any engine with queued/pending submissions. */
    const bool active = (fBcsSeqno > fBcsFenceCompleted) ||
                        (fRingRCS  && fRingRCS->pendingCount) ||
                        (fRingBCS  && fRingBCS->pendingCount) ||
                        (fRingVCS  && fRingVCS->pendingCount);
    /* 5.0.464: one shared time-windowed snapshot. ioreg on MyIntelGPU,
     * MyIntelAccelMTL delegation and Stats.app can all read this property;
     * consuming submit deltas on every read let the second reader see 0%.
     * Refresh at most once per 100 ms (50 ms while active), no locks so an
     * IORegistry query can never deadlock an IOKit workloop. */
    const uint64_t kWindowNs = 100000000ULL;
    if (!fPerfInit || !fPerfLastTime || nowNs < fPerfLastTime) {
        fPerfLastDev = dev;
        fPerfLastRen = ren;
        fPerfLastBlit = blit;
        fPerfLastTime = nowNs;
        fPerfUtilDev = fPerfUtilRen = fPerfUtilBlit = 0;
        fPerfBusyUntilNs = 0;
        fPerfInit = true;
    } else {
        const uint64_t dtNs = nowNs - fPerfLastTime;
        if (dtNs >= (active ? (kWindowNs / 2ULL) : kWindowNs)) {
            const uint64_t dDev  = dev  >= fPerfLastDev  ? (dev  - fPerfLastDev)  : 0;
            const uint64_t dRen  = ren  >= fPerfLastRen  ? (ren  - fPerfLastRen)  : 0;
            const uint64_t dBlit = blit >= fPerfLastBlit ? (blit - fPerfLastBlit) : 0;
            const uint64_t kBatchBusyNs = 10000000ULL;
            auto calcUtil = [&](uint64_t delta) -> uint32_t {
                if (delta == 0)
                    return 0;
                uint64_t busyNs = (delta > (UINT64_MAX / kBatchBusyNs))
                    ? UINT64_MAX : (delta * kBatchBusyNs);
                uint64_t pct = (busyNs > (UINT64_MAX / 100ULL))
                    ? 100ULL : ((busyNs * 100ULL) / dtNs);
                if (pct == 0)
                    return 1;
                return (pct > 100ULL) ? 100U : (uint32_t)pct;
            };
            utilDev  = calcUtil(dDev);
            utilRen  = calcUtil(dRen);
            utilBlit = calcUtil(dBlit);
            if (active) {
                if (utilDev == 0) utilDev = 1;
                if (utilRen == 0) utilRen = 1;
                if (utilBlit == 0) utilBlit = 1;
            }
            fPerfLastDev = dev;
            fPerfLastRen = ren;
            fPerfLastBlit = blit;
            fPerfLastTime = nowNs;
            __sync_synchronize();
            fPerfUtilDev = utilDev;
            fPerfUtilRen = utilRen;
            fPerfUtilBlit = utilBlit;
            if (utilDev || utilBlit)
                fPerfBusyUntilNs = nowNs + 700000000ULL; /* 700 ms tail for ~1 Hz pollers */
            __sync_synchronize();
        } else if (nowNs > fPerfBusyUntilNs && dtNs >= kWindowNs) {
            fPerfLastDev = dev;
            fPerfLastRen = ren;
            fPerfLastBlit = blit;
            fPerfLastTime = nowNs;
            __sync_synchronize();
            fPerfUtilDev = fPerfUtilRen = fPerfUtilBlit = 0;
            __sync_synchronize();
        }
    }
    __sync_synchronize();
    utilDev  = fPerfUtilDev;
    utilRen  = fPerfUtilRen;
    utilBlit = fPerfUtilBlit;
    if (active) {
        if (utilDev == 0) utilDev = 1;
        if (utilRen == 0) utilRen = 1;
        if (utilBlit == 0) utilBlit = 1;
    }

    const uint64_t vramFree = (gemMax > inUse) ? (gemMax - inUse) : 0;

    OSDictionary *dict = OSDictionary::withCapacity(12);
    if (!dict)
        return nullptr;
    auto addU64 = [&](const char *k, uint64_t v) {
        OSNumber *n = OSNumber::withNumber(v, 64);
        if (n) { dict->setObject(k, n); n->release(); }
    };
    auto addU32 = [&](const char *k, uint32_t v) {
        OSNumber *n = OSNumber::withNumber((uint64_t)v, 32);
        if (n) { dict->setObject(k, n); n->release(); }
    };

    addU32("Device Utilization %", utilDev);
    addU32("GPU Activity(%)", utilDev);
    addU32("Renderer Utilization %", utilRen);
    addU32("Tiler Utilization %", 0);
    addU32("Blitter Utilization %", utilBlit);
    addU64("In use system memory", inUse);
    addU64("Alloc system memory", gemMax);
    addU64("vramUsedBytes", inUse);
    addU64("vramFreeBytes", vramFree);
    addU32("Core Clock(MHz)", mhz);
    return dict;
}

OSObject *MyIntelGPU::copyProperty(const OSSymbol *aKey) const {
    if (aKey && aKey->isEqualTo("PerformanceStatistics")) {
        if (OSDictionary *d = makePerformanceStatistics())
            return d; /* refcount 1 */
    }
    return IOService::copyProperty(aKey);
}

bool MyIntelGPU::serializeProperties(OSSerialize *s) const {
    if (OSDictionary *d = makePerformanceStatistics()) {
        const_cast<MyIntelGPU *>(this)->setProperty("PerformanceStatistics", d);
        d->release();
    }
    return IOService::serializeProperties(s);
}

void MyIntelGPU::publishBcsTelemetry(void) {
    if (fBcsPubValid && fBcsPubSubmitted == fBcsSeqno && fBcsPubCompleted == fBcsFenceCompleted)
        return;
    fBcsPubValid = true;
    fBcsPubSubmitted = fBcsSeqno;
    fBcsPubCompleted = fBcsFenceCompleted;
    setProperty("BCS0RingInitialized", isBcsRingInitialized());
    setProperty("BCS0Submitted", (uint64_t)fBcsSeqno, 32);
    setProperty("BCS0Completed", fBcsFenceCompleted, 64);
    setProperty("BCS0LiteRestore", (uint64_t)getBcsLiteRestores(), 32);
    setProperty("BCS0Dropped", (uint64_t)getBcsDropped(), 32);
    /* Cursor telemetry: distinguishes "HW not consuming" (head frozen) from
     * "bookkeeping lost space" (head ahead, space still 0) on the next boot. */
    setProperty("BCS0Pending", (uint64_t)getBcsPending(), 32);
    if (fRingBCS) {
        setProperty("BCS0RingHead", (uint64_t)fRingBCS->head, 32);
        setProperty("BCS0RingTail", (uint64_t)fRingBCS->tail, 32);
        setProperty("BCS0RingSpace", (uint64_t)fRingBCS->space, 32);
    }
}

MyIntelGEMBuffer *MyIntelGPU::acquireBcsBatchBufferLocked(uint32_t *slotOut, uint32_t *seqnoOut) {
    if (!slotOut || !seqnoOut)
        return NULL;
    if (!bcsFenceEnsureLocked())
        return NULL;

    retireBcsSlotsLocked();

    uint32_t idx = kMyIntelBcsPoolSize;

    for (uint32_t i = 0; i < fBcsBatchPoolCount; i++) {
        if (bcsSlotCompleteLocked(i)) {
            idx = i;
            break;
        }
    }
    if (idx == kMyIntelBcsPoolSize && fBcsBatchPoolCount < kMyIntelBcsPoolSize) {
        MyIntelGEMBuffer *buf =
            gemBufferCreate(0x1000u, GEM_FLAG_CPU_READ | GEM_FLAG_CPU_WRITE, (uint32_t *)fGsm, fGttTotal,
                            (void *)fApertureVA, fApertureSize, &MyIntelGPU::ggttInvalidateTrampoline, this);
        if (!buf)
            return NULL;
        if (!lrcMapBatchPages(fRingBCS, buf->ggttOffset, buf->pagesPhys, buf->pages)) {
            gemBufferDestroy(buf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
            return NULL;
        }
        idx = fBcsBatchPoolCount;
        fBcsBatchPool[fBcsBatchPoolCount++] = buf;
        fBcsSlotSeqno[idx] = 0;
    }

    for (uint32_t spin = 0; idx == kMyIntelBcsPoolSize && spin < 12; spin++) {
        if (spin == 0)
            IODelay(1);
        else if (spin < 4)
            IODelay(2);
        else
            IODelay(5);
        retireBcsSlotsLocked(); /* count fence-completed slots exactly once */
        for (uint32_t i = 0; i < fBcsBatchPoolCount; i++) {
            if (bcsSlotCompleteLocked(i)) {
                idx = i;
                break;
            }
        }
    }
    if (idx >= kMyIntelBcsPoolSize) {
        IOLog("pool full %u %u\n", fBcsBatchPoolCount, fBcsSeqno);
        dumpBcsEngineStateLocked();
        return NULL;
    }

    uint32_t seq = fBcsSeqno + 1u;
    if (seq == 0)
        seq = 1u;
    fBcsSeqno = seq;
    fBcsSlotSeqno[idx] = seq;
    volatile uint32_t *slot = (volatile uint32_t *)((uint8_t *)fBcsFenceBuf->cpuAddr + idx * 4u);
    *slot = 0;
    clflushRange((void *)slot, 4u);

    *slotOut = idx;
    *seqnoOut = seq;
    return fBcsBatchPool[idx];
}

kern_return_t MyIntelGPU::submitBcsRectCopy(MyIntelGEMBuffer *src, MyIntelGEMBuffer *dst, uint32_t srcX, uint32_t srcY,
                                            uint32_t dstX, uint32_t dstY, uint32_t width, uint32_t height, uint32_t pitch,
                                            uint32_t *outSlot, uint32_t *outSeqno, bool waitForCompletion,
                                            uint32_t srcPitch) {
    if (!src || !dst)
        return kIOReturnBadArgument;
    if (src->magic != GEM_BUFFER_MAGIC || dst->magic != GEM_BUFFER_MAGIC)
        return kIOReturnBadArgument;
    if (src->ggttOffset < GEM_RESERVED_BOOT_FB_BYTES || dst->ggttOffset < GEM_RESERVED_BOOT_FB_BYTES)
        return kIOReturnBadArgument;
    if (width == 0 || height == 0)
        return kIOReturnBadArgument;
    if (width > 0x7FFFu || height > 0x7FFFu)
        return kIOReturnBadArgument;
    if (srcX > 0x7FFFu || srcY > 0x7FFFu)
        return kIOReturnBadArgument;
    if (dstX > 0x7FFFu || dstY > 0x7FFFu)
        return kIOReturnBadArgument;
    if (pitch == 0)
        pitch = width * 4u;
    /* srcPitch 0 = both surfaces share the destination pitch (the historical
     * single-pitch ABI). The blitter itself always had two pitch fields
     * (XY_FAST_COPY_BLT DW1 = dst, DW7 = src), so a caller whose source stride
     * differs no longer has to fall back to a CPU copy. */
    if (srcPitch == 0)
        srcPitch = pitch;
    if ((pitch & 3u) || (srcPitch & 3u) || width > (pitch >> 2) || width > (srcPitch >> 2))
        return kIOReturnBadArgument;
    if (srcX + width > (srcPitch >> 2))
        return kIOReturnBadArgument;
    if (dstX + width > (pitch >> 2))
        return kIOReturnBadArgument;
    if ((uint64_t)(srcY + height) * srcPitch > src->size)
        return kIOReturnBadArgument;
    if ((uint64_t)(dstY + height) * pitch > dst->size)
        return kIOReturnBadArgument;

    if (!fAccelInitialized || !fRingBCS || !fRingCallbacks || !ringIsInitialized(fRingBCS))
        return kIOReturnNotReady;

    uint64_t tA = mach_absolute_time();

    IOLock *lock = getEngineLock();
    if (!lock)
        return kIOReturnNotReady;

    IOLockLock(lock);
    uint64_t tB = mach_absolute_time();
    if (fRingBCS->pendingCount >= RING_PENDING_MAX) {
        /* Inline reclaim: drain the pending queue via kickRingLocked before
         * giving up. Re-check after — only Busy if still full. */
        kickRingLocked(fRingBCS);
        IODebug("submitBcsRectCopy: inline kick attempt: pendingCount=%u (was full)", fRingBCS->pendingCount);
        if (fRingBCS->pendingCount >= RING_PENDING_MAX) {
            IOLockUnlock(lock);
            return kIOReturnBusy;
        }
    }

    uint32_t slotIdx = 0;
    uint32_t fenceSeqno = 0;
    MyIntelGEMBuffer *batch = acquireBcsBatchBufferLocked(&slotIdx, &fenceSeqno);
    if (!batch) {
        IOLockUnlock(lock);
        return kIOReturnNoMemory;
    }

    const uint32_t fenceAddr = fBcsFenceBuf->ggttOffset + slotIdx * 4u;
    uint32_t dw = emitBcsBlitRect((uint32_t *)batch->cpuAddr, dst->ggttOffset, pitch, src->ggttOffset, srcPitch, dstX,
                                  dstY, srcX, srcY, width, height, fenceAddr, fenceSeqno);
    if (dw == 0) {
        bcsReleaseSlotLocked(slotIdx);
        IOLockUnlock(lock);
        return kIOReturnBadArgument;
    }
    clflushRange(batch->cpuAddr, 0x1000u);
    uint64_t tC = mach_absolute_time();

    if (!lrcMapBatchPages(fRingBCS, src->ggttOffset, src->pagesPhys, src->pages) ||
        !lrcMapBatchPages(fRingBCS, dst->ggttOffset, dst->pagesPhys, dst->pages)) {
        bcsReleaseSlotLocked(slotIdx);
        IOLockUnlock(lock);
        return kIOReturnError;
    }

    uint64_t tD = mach_absolute_time();

    uint32_t slot = (fRingBCS->pendingHead + fRingBCS->pendingCount) % RING_PENDING_MAX;
    fRingBCS->pendingQueue[slot].ggtt = batch->ggttOffset;
    fRingBCS->pendingQueue[slot].taskType = kMyIntelTaskTypeBcsCopyRect;
    fRingBCS->pendingQueue[slot].packetData = 0;
    fRingBCS->pendingQueue[slot].seqno = 0;
    fRingBCS->pendingQueue[slot].slot = slotIdx;
    fRingBCS->pendingCount++;
    fRingBCS->workPending = true;
    if (outSlot)
        *outSlot = slotIdx;
    if (outSeqno)
        *outSeqno = fenceSeqno;
    IOLockUnlock(lock);

    kickCommandSet2();
    if (fKickPending)
        kickCommandSet2();
    uint64_t tE = mach_absolute_time();

    uint64_t nsA = 0, nsB = 0, nsC = 0, nsD = 0, nsE = 0;
    absolutetime_to_nanoseconds(tA, &nsA);
    absolutetime_to_nanoseconds(tB, &nsB);
    absolutetime_to_nanoseconds(tC, &nsC);
    absolutetime_to_nanoseconds(tD, &nsD);
    absolutetime_to_nanoseconds(tE, &nsE);
    IODebug("[bcs-time] slot=%u lock=%llu alloc_emit=%llu map=%llu kick=%llu us total=%llu", slotIdx,
            (nsB - nsA) / 1000, (nsC - nsB) / 1000, (nsD - nsC) / 1000, (nsE - nsD) / 1000, (nsE - nsA) / 1000);

    /* 5.0.428 backpressure: optionally poll the pool fence word (same pattern as
     * submitBcsColorFill waitForCompletion) so callers do not report completion
     * before the blitter actually retired the batch. Timeout returns Busy; the
     * batch stays queued and its slot is only reused once the fence lands
     * (bcsSlotCompleteLocked), so falling back to CPU copy stays safe. */
    if (waitForCompletion && fBcsFenceBuf && fBcsFenceBuf->cpuAddr) {
        volatile uint32_t *fp = (volatile uint32_t *)((uint8_t *)fBcsFenceBuf->cpuAddr + slotIdx * 4u);
        bool seen = false;
        for (uint32_t i = 0; i < 200; i++) {
            __sync_synchronize();
            if (*fp == fenceSeqno) {
                seen = true;
                break;
            }
            IODelay(50);
        }
        if (!seen) {
            IOLog("2d bcs %u/%u\n", slotIdx, fenceSeqno);
            return kIOReturnBusy;
        }
    }

    return kIOReturnSuccess;
}

kern_return_t MyIntelGPU::submitBcsColorFill(MyIntelGEMBuffer *dst, uint32_t offset, uint32_t length, uint32_t color,
                                            uint32_t *outSlot, uint32_t *outSeqno, bool waitForCompletion) {
    if (!dst || dst->magic != GEM_BUFFER_MAGIC)
        return kIOReturnBadArgument;
    if (dst->ggttOffset < GEM_RESERVED_BOOT_FB_BYTES)
        return kIOReturnBadArgument;
    if (length == 0 || (length & 3u) || (offset & 3u))
        return kIOReturnBadArgument;
    if (length > 0x100000u || (uint64_t)offset + length > dst->size)
        return kIOReturnBadArgument;

    if (!fAccelInitialized || !fRingBCS || !fRingCallbacks || !ringIsInitialized(fRingBCS))
        return kIOReturnNotReady;

    IOLock *lock = getEngineLock();
    if (!lock)
        return kIOReturnNotReady;

    IOLockLock(lock);
    if (fRingBCS->pendingCount >= RING_PENDING_MAX) {
        kickRingLocked(fRingBCS);
        if (fRingBCS->pendingCount >= RING_PENDING_MAX) {
            IOLockUnlock(lock);
            return kIOReturnBusy;
        }
    }

    uint32_t slotIdx = 0;
    uint32_t fenceSeqno = 0;
    MyIntelGEMBuffer *batch = acquireBcsBatchBufferLocked(&slotIdx, &fenceSeqno);
    if (!batch) {
        IOLockUnlock(lock);
        return kIOReturnNoMemory;
    }

    const uint32_t fenceAddr = fBcsFenceBuf->ggttOffset + slotIdx * 4u;
    uint32_t *cs = (uint32_t *)batch->cpuAddr;
    uint64_t addr = dst->ggttOffset + offset;
    uint32_t remaining = length;
    while (remaining) {
        uint32_t chunk = remaining > 0x4000u ? 0x4000u : remaining;
        bool last = (chunk == remaining);
        uint32_t n = emitBcsColorFill(cs, addr, chunk, 1, color, last ? fenceAddr : 0, last ? fenceSeqno : 0, last);
        if (n == 0) {
            bcsReleaseSlotLocked(slotIdx);
            IOLockUnlock(lock);
            return kIOReturnBadArgument;
        }
        cs += n;
        addr += chunk;
        remaining -= chunk;
    }
    clflushRange(batch->cpuAddr, 0x1000u);

    if (!lrcMapBatchPages(fRingBCS, dst->ggttOffset, dst->pagesPhys, dst->pages)) {
        bcsReleaseSlotLocked(slotIdx);
        IOLockUnlock(lock);
        return kIOReturnError;
    }

    uint32_t slot = (fRingBCS->pendingHead + fRingBCS->pendingCount) % RING_PENDING_MAX;
    fRingBCS->pendingQueue[slot].ggtt = batch->ggttOffset;
    fRingBCS->pendingQueue[slot].taskType = kMyIntelTaskTypeBcsColorFill;
    fRingBCS->pendingQueue[slot].packetData = 0;
    fRingBCS->pendingQueue[slot].seqno = 0;
    fRingBCS->pendingQueue[slot].slot = slotIdx;
    fRingBCS->pendingCount++;
    fRingBCS->workPending = true;
    if (outSlot)
        *outSlot = slotIdx;
    if (outSeqno)
        *outSeqno = fenceSeqno;
    IOLockUnlock(lock);

    kickCommandSet2();
    if (fKickPending)
        kickCommandSet2();

    if (waitForCompletion && outSlot && outSeqno && fBcsFenceBuf && fBcsFenceBuf->cpuAddr) {
        volatile uint32_t *fp = (volatile uint32_t *)((uint8_t *)fBcsFenceBuf->cpuAddr + *outSlot * 4u);
        bool seen = false;
        for (uint32_t i = 0; i < 200; i++) {
            __sync_synchronize();
            if (*fp == *outSeqno) {
                seen = true;
                break;
            }
            IODelay(50);
        }
        /* Report the timeout: the batch is still queued, so pretending success
         * lets the caller pile up new submissions on a pool it never freed. */
        if (!seen)
            return kIOReturnBusy;
    }

    return kIOReturnSuccess;
}

#pragma mark -
#pragma mark - safeInitInterrupts

#pragma mark -
#pragma mark - safeInitInterrupts

/*
 * ─────────────────────────────────────────────────────────────────
 *  bool MyIntelGPU::safeInitInterrupts(void)
 *
 * Interrupt System
 *
 * initInterrupts() start() :
 * 1. IODelay(2000) = 2ms HW Register
 * 2. MMIO framebuffer
 * 3. (re-entrant) — init → return true
 *
 * Kernel State
 * setProperties(), handleMessage(), IOFramebuffer::start()
 *
 *  Reference:
 * Linux i915: intel_irq_install() display init
 * i915_probe() — race condition
 *─────────────────────────────────────────────────────────────────
 */
bool MyIntelGPU::safeInitInterrupts(void) {
    IODebug("safeInitInterrupts: START");

    /* 2.0.227: stop() gate — never touch HW / framebuffer mid-teardown */
    if (fStopping) {
        IODebug("safeInitInterrupts: SKIP (stop() in progress)");
        return false;
    }

#if MYINTEL_THIN_BRIDGE
    if (!fInterruptsArmed) {
        armEngineInterrupts();
    }
    return fInterruptsArmed;
#else
    /* Ensure unified master interrupt handler is armed */
    if (!fInterruptsArmed) {
        armEngineInterrupts();
    }

    /*
     * Re-entrant guard — init
     */
    if (fFramebuffer && fFramebuffer->isInterruptsReady()) {
        IODebug("safeInitInterrupts: already initialized");
        return true;
    }

    if (!fFramebuffer) {
        /* 2.0.227: no second armEngineInterrupts() call here — the call
         * above already ran the enable chain. A redundant call was the
         * 4065+4078 double-arm. */
        IODebug("safeInitInterrupts: GPU-only mode");
        return fInterruptsArmed;
    }

    if (!fRegs) {
        IODebug("safeInitInterrupts: ERROR — MMIO not mapped");
        return false;
    }

    if (!isValidRegs()) {
        IODebug("safeInitInterrupts: ERROR — MMIO regs VA invalid (fRegs=%p, no real BAR0?)", fRegs);
        return false;
    }

    /*
     * 2000 microseconds (2 )
     * Hardware Register GPU
     * Kernel
     *
     * IODelay() busy-wait → yield CPU
     * delay (2ms)
     */
    IODebug("safeInitInterrupts: Delaying 2000us...");
    IODelay(2000);

    /*
     * initInterrupts()
     */
    IODebug("safeInitInterrupts: Calling initInterrupts...");
    bool ok = fFramebuffer->initInterrupts(this);

    if (ok) {
        IODebug("safeInitInterrupts: Enabling Vblank interrupt on Pipe A...");
        fFramebuffer->enableVblankInterrupt(0);
    }

    IODebug("safeInitInterrupts: %s", ok ? "OK" : "FAILED");
    return ok;
#endif
}

#pragma mark -
#pragma mark - setProperties (Lazy Interrupt Trigger)

/*
 * ─────────────────────────────────────────────────────────────────
 *  IOReturn MyIntelGPU::setProperties(OSObject *properties)
 *
 * Property Changes IORegistry
 *
 * Lazy Trigger safeInitInterrupts():
 * - IOFramebuffer User Space set property
 * → Interrupt System
 * - init interrupt start()
 *
 *  Reference:
 *    IORegistryEntry::setProperties()
 * IOFramebuffer (binding)
 *─────────────────────────────────────────────────────────────────
 */
IOReturn MyIntelGPU::setProperties(OSObject *properties) {
    IODebug("setProperties: called");

    /*
     * Lazy init interrupts — → init
     *
     * trigger interrupt
     * IOFramebuffer (
     * start() kext )
     */
#if MYINTEL_THIN_BRIDGE
    if (!fInterruptsArmed) {
        IODebug("setProperties: Triggering thin-bridge safeInitInterrupts");
        safeInitInterrupts();
    }
#else
    if (!fFramebuffer || !fFramebuffer->isInterruptsReady()) {
        IODebug("setProperties: Triggering safeInitInterrupts");
        safeInitInterrupts();
    }
#endif

    /*
     * super class IOKit property
     */
    return super::setProperties(properties);
}

#pragma mark -
#pragma mark - notifyVblank

/*
 * ─────────────────────────────────────────────────────────────────
 void MyIntelGPU::notifyVblank(void) {
#if !MYINTEL_THIN_BRIDGE
    if (fDisplayFramebuffer) {
        fDisplayFramebuffer->handleVblank();
    }
#endif
}
 *─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::notifyVblank(void) {
#if !MYINTEL_THIN_BRIDGE
    if (fDisplayFramebuffer) {
        fDisplayFramebuffer->handleVblank();
    }
#endif
}

/*
 * ─────────────────────────────────────────────────────────────────
 *  IOKit MetaClass Registration
 *
 * Apple's IOKit runtime instance
 * factory method
 *
 * OSDefineMetaClassAndStructors
 *
 * IOKit Matching Dictionary:
 * IOPCIDevice match Info.plist
 * IONameMatch IOPCIMatch key
 *
 *  Example Info.plist snippet:
 *
 *    <key>IOPCIMatch</key>
 *    <string>0x8086 0x4691</string>    // Alder Lake-P GT2
 *
 * match ID:
 *    <string>0x8086 0x4680 0x8086 0x468b 0x8086 0x4691 0x8086 0x4692</string>
 * ─────────────────────────────────────────────────────────────────
 */

/*
 * (extern "C") IOKit library probe
 * custom IOService matching:
 *
 *   static MyIntelGPU *ourInstance = NULL;
 *
 *   MyIntelGPU *MyIntelGPU::probe(IOService *provider, SInt32 *score) {
 *       ...
 *   }
 *
 * standard IOPCIDevice match Info.plist
 * override probe()
 */
