#include "MyIntelGPU.hpp"
#include "MyIntelMedia.hpp"
#include <IOKit/IOLib.h>

/*
 * IODebug — Debug output to kernel log
 * Uses IOLog with function name and line number
 */
#include "myintel_debuglog.h"
#define IODebug(fmt, ...) MYINTEL_DEBUGLOG("MyIntelMedia", fmt, ##__VA_ARGS__)

#pragma mark -
#pragma mark - initMediaEngines

/*
 * ─────────────────────────────────────────────
 *  bool MyIntelGPU::initMediaEngines(void)
 *
 *  Native Gen12 LP media topology (ADL-P / RPL-U).
 *
 *  GEN11_GT_VEBOX_VDBOX_DISABLE is at 0x9140 (NOT 0x138010 — that is
 *  MTL_GT_ACTIVITY_FACTOR; the old code read the wrong register).
 *  Semantics: MEDIA_VER_FULL >= 12.55 = enable bits; RPL-U binds adl_p_info
 *  older = disable bits (inverted) -- RPL-U/adl_p is 12.00, so invert. Topology below is the fuse result
 *  ANDed with a platform whitelist of slots with a proven command
 *  path, so phantom slots can never be exposed by a stray fuse read.
 *
 *  This driver currently enumerates the ADL-P/RPL-U topology documented by
 *  i915: VCS0, VCS2, and VECS0. This is a platform whitelist, not a
 *  runtime fuse read; do not expose additional engines until their fuse
 *  semantics and command paths have been validated on the target hardware.
 *  bit = 1 -> supported instance.
 *
 *    bit 0  -> VDBOX[0] VCS0  @ 0x1C0000
 *    bit 1  -> VDBOX[1] VCS2  @ 0x1D0000  (second physical VDBOX)
 *    bit 16 -> VEBOX[0] VECS0 @ 0x1C8000
 *    bit 17 -> VEBOX[1] VECS1 @ 0x1D8000
 *
 *  VDBOX[2] (VCS1 @ 0x1C4000) and VDBOX[3] (VCS3 @ 0x1D4000) are not
 *  instantiated on U-series silicon and stay disabled.
 *
 *  Upstream cross-check: i915 adl_p_info advertises VCS0, VCS2, and VECS0.
 *  Enumeration is not proof of command-submission support; ring status is
 *  published separately after hardware initialization.
 *
 *  @return true if at least one VDBOX is available
 * ─────────────────────────────────────────────
 */
bool MyIntelGPU::initMediaEngines(void) {
    IODebug("Phase 7: initMediaEngines()");

    if (!fRegs || !isValidRegs()) {
        IODebug("MediaEngines: SKIP - MMIO not available");
        return false;
    }

    /* Fuse read (textbook intel_engine_cs.c media-fuse application):
     * GEN11_GT_VEBOX_VDBOX_DISABLE is at 0x9140 (the old code read
     * 0x138010 = MTL_GT_ACTIVITY_FACTOR and misnamed it). MEDIA_VER_FULL
     * >= 12.55 has ENABLE semantics; older parts invert. RPL-U (0xA7AC)
     * is adl_p_info = GT/Media 12.00 (< 12.55), so bits are disables
     * here and must be inverted. SFC: only on >= 12.55 does textbook
     * read HSW_PAVP_FUSE1 (0x911C) XEHP_SFC_ENABLE_MASK; below that
     * sfc_mask stays ~0 (init default 0xF covers the used pairs). */
    uint32_t vdboxFuseMask = 0, veboxFuseMask = 0, sfcFuseMask = 0xF;
    if (forceWakeGet()) {
        uint32_t mediaFuse = readReg32(GEN11_GT_VEBOX_VDBOX_DISABLE_REG);
        if (fGraphicsVer < 0xC5)
            mediaFuse = ~mediaFuse;
        vdboxFuseMask = mediaFuse & GEN11_GT_VDBOX_ENABLE_MASK;
        veboxFuseMask = (mediaFuse & GEN11_GT_VEBOX_ENABLE_MASK) >> 16;
        if (fGraphicsVer >= 0xC5)
            sfcFuseMask = (readReg32(HSW_PAVP_FUSE1_REG) & XEHP_SFC_ENABLE_MASK) >> 24;
        forceWakePut();
    }
    IODebug("MediaEngines: fuse vdbox=0x%X vebox=0x%X sfc=0x%X", vdboxFuseMask, veboxFuseMask, sfcFuseMask);

    /* Platform whitelist ANDed with the fuse: only slots with a proven
     * command path are enumerated (VCS0 phys0, VCS2 phys2). */
    const uint32_t gen12SupportedMediaMask = fDeviceID == 0xA7AC ? 0x00000003U : 0U;
    if (gen12SupportedMediaMask == 0) {
        IODebug("MediaEngines: unsupported PCI device 0x%04X — keeping engines disabled", fDeviceID);
    }

    fVdboxDisableMask = (~vdboxFuseMask) & 0xFFu;
    IODebug("MediaEngines: supported mask = 0x%08X (fused-off phys mask = 0x%08X)", gen12SupportedMediaMask,
            fVdboxDisableMask);

    /* ── Detect VDBOX instances (VCS0-VCS3) ── */
    static const uint32_t vdboxBases[] = {VCS0_BASE_REAL, VCS2_BASE_REAL, 0x1C4000, 0x1D4000};
    fActiveVdboxCount = 0;

    /* Slot order: 0=phys0 (VCS0), 1=phys2 (VCS2), 2=phys1, 3=phys3.
     * hasSfc per gen11_vdbox_has_sfc() Gen12 rule: even physical
     * instances always have SFC; odd only if previous even fused off
     * (and sfcFuseMask pair bit set). */
    static const uint32_t vdboxPhys[4] = {0, 2, 1, 3};
    for (int i = 0; i < 4; i++) {
        uint32_t phys = vdboxPhys[i];
        bool available = ((gen12SupportedMediaMask & (1U << i)) != 0) && ((vdboxFuseMask & (1U << phys)) != 0);
        fVdboxInstances[i].mmioBase = vdboxBases[i];
        fVdboxInstances[i].sfcBase = vdboxBases[i]; /* forced-lock regs are engine-relative (+0x88C) */
        fVdboxInstances[i].auxInvReg = 0;
        fVdboxInstances[i].index = (uint8_t)i;
        fVdboxInstances[i].hasSfc =
            ((sfcFuseMask & (1U << (phys / 2))) != 0) &&
            ((phys % 2 == 0) || ((vdboxFuseMask & (1U << (phys - 1))) == 0));
        fVdboxInstances[i].enumerated = available;

        if (available) {
            fActiveVdboxCount++;
            IODebug("MediaEngines: VDBOX[%d] @ 0x%06X AVAILABLE", i, vdboxBases[i]);
        } else {
            IODebug("MediaEngines: VDBOX[%d] @ 0x%06X DISABLED", i, vdboxBases[i]);
        }
    }

    /* ── Detect VEBOX instances (VECS0-VECS1) ── */
    static const uint32_t veboxBases[] = {0x1C8000, 0x1D8000};
    fActiveVeboxCount = 0;

    for (int i = 0; i < 2; i++) {
        bool available = (gen12SupportedMediaMask & (1U << (16 + i))) != 0;
        fVeboxInstances[i].mmioBase = veboxBases[i];
        fVeboxInstances[i].auxInvReg = 0;
        fVeboxInstances[i].index = (uint8_t)i;
        fVeboxInstances[i].enumerated = available;

        if (available) {
            fActiveVeboxCount++;
            IODebug("MediaEngines: VEBOX[%d] @ 0x%06X AVAILABLE", i, veboxBases[i]);
        } else {
            IODebug("MediaEngines: VEBOX[%d] @ 0x%06X DISABLED", i, veboxBases[i]);
        }
    }

    IODebug("MediaEngines: enumerated %u VDBOX + %u VEBOX", fActiveVdboxCount, fActiveVeboxCount);
    return (fActiveVdboxCount > 0);
}

#pragma mark -
#pragma mark - setMediaClockGating

/*
 * ─────────────────────────────────────────────
 *  void MyIntelGPU::setMediaClockGating(void)
 *
 *  Disable clock gating on IECP and ALN inside
 *  each present VDBOX instance.
 *
 *  Without this, the media pipeline may stall
 *  when exiting deep C-states (RC6).
 *
 *  Register layout (offsets are relative to the
 *  VDBOX *instance* mmio_base — i915
 *  gt/intel_engine_regs.h:255 VDBOX_CGCTL3F10(base)):
 *    base + 0x3F10  → CGCTL3F10 · IECPUNIT_CLKGATE_DIS bit 22
 *    base + 0x3F18  → CGCTL3F18 · ALNUNIT_CLKGATE_DIS  bit 13
 *
 *  These registers live in the media forcewake
 *  domains (i915 intel_uncore.c:1349), so they
 *  read back 0 unless VDBOX forcewake is held.
 * ─────────────────────────────────────────────
 */
void MyIntelGPU::setMediaClockGating(void) {
    IODebug("Phase 7: setMediaClockGating()");

    if (!fRegs || !isValidRegs())
        return;

    mediaForceWakeGet();

    static const int vdboxInstances[] = {0, 1};

    for (size_t n = 0; n < sizeof(vdboxInstances) / sizeof(vdboxInstances[0]); n++) {
        int i = vdboxInstances[n];
        if (!fVdboxInstances[i].enumerated)
            continue;

        uint32_t base = fVdboxInstances[i].mmioBase;

        uint32_t iecpBefore = readReg32(base + VDBOX_CGCTL_3F10_OFF);
        writeReg32(base + VDBOX_CGCTL_3F10_OFF, iecpBefore | VDBOX_CGCTL_IECP_DIS);
        uint32_t iecpAfter = readReg32(base + VDBOX_CGCTL_3F10_OFF);

        uint32_t alnBefore = readReg32(base + VDBOX_CGCTL_3F18_OFF);
        writeReg32(base + VDBOX_CGCTL_3F18_OFF, alnBefore | VDBOX_CGCTL_ALN_DIS);
        uint32_t alnAfter = readReg32(base + VDBOX_CGCTL_3F18_OFF);

        IODebug("MediaEngines: CGCTL VDBOX%d base=0x%06X "
                "IECP 0x%08X->0x%08X (bit22 %s) "
                "ALN 0x%08X->0x%08X (bit13 %s)",
                i, base, iecpBefore, iecpAfter, (iecpAfter & VDBOX_CGCTL_IECP_DIS) ? "LATCHED" : "DROPPED", alnBefore,
                alnAfter, (alnAfter & VDBOX_CGCTL_ALN_DIS) ? "LATCHED" : "DROPPED");
    }
}

#pragma mark -
#pragma mark - publishMediaProperties

/*
 * ─────────────────────────────────────────────
 *  void MyIntelGPU::publishMediaProperties(void)
 *
 *  Publish enumerated topology and command-ring status separately.
 *
 *  Codec capabilities are intentionally not published here: the current
 *  VCS command path is not integrated with VideoToolbox / AppleGVA.
 * ─────────────────────────────────────────────
 */
void MyIntelGPU::publishMediaProperties(void) {
    IODebug("Phase 7: publishMediaProperties()");

    setProperty("VCS0RingInitialized", fRingVCS != NULL);
    setProperty("VCS2RingInitialized", fRingVCS2 != NULL);
    setProperty("VECS0RingInitialized", fRingVECS != NULL);
    /* BCS0* (Blitter): ring status + submit/complete counters. Kept in the
     * same node as the other engines so `ioreg -rc MyIntelGPU -d 1` shows the
     * full 4-engine picture even when `log show` hides IOLog on new macOS. */
    publishBcsTelemetry();
    uint32_t mediaStatus = (fActiveVdboxCount > 0) ? ((fRingVCS != NULL) ? 2 : 1) : 0;
    setProperty("IntelMediaStatus", (uint64_t)mediaStatus, 32);

    IODebug("MediaEngines: diagnostic topology published; codec API not advertised");
}

#pragma mark -
#pragma mark - startPhase7Media

/*
 * ─────────────────────────────────────────────
 *  bool MyIntelGPU::startPhase7Media(void)
 *
 *  Orchestrate Phase 7 Media Engine initialization:
 *    1. initMediaEngines     — detect VDBOX/VEBOX
 *    2. setMediaClockGating  — disable clock gating
 *    3. publishMediaProperties — IORegistry props
 *
 *  Called from MyIntelGPU::start() after Phase 6
 *  power management (force wake / RC6) is established.
 *
 *  @return true if media is usable (at least 1 VDBOX)
 * ─────────────────────────────────────────────
 */
bool MyIntelGPU::startPhase7Media(void) {
    IODebug("=== Phase 7: Media Engines Start ===");

    if (!initMediaEngines()) {
        IODebug("Phase 7: initMediaEngines FAILED");
        fMediaInitialized = false;
        return false;
    }

    setMediaClockGating();
    publishMediaProperties();

    fMediaInitialized = true;
    IODebug("=== Phase 7: Media Engines %s ===", fMediaInitialized ? "OK" : "FAILED");
    return fMediaInitialized;
}
