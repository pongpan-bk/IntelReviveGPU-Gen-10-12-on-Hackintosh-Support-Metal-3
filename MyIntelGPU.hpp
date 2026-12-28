#ifndef __MY_INTEL_GPU_HPP__
#define __MY_INTEL_GPU_HPP__

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pci/IOPCIDevice.h>
/* kIOInterruptTypePCIMessagedX (MSI-X) was added to IOPCIDevice.h in later
 * MacKernelSDK versions.  Define the XNU value here as a fallback so older
 * SDKs still compile; the bit is adjacent to kIOInterruptTypePCIMessaged. */
#ifndef kIOInterruptTypePCIMessagedX
#define kIOInterruptTypePCIMessagedX 0x00020000
#endif
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>

/* Phase 5 — GEM Buffer + Ring Buffer includes */
#include "MyIntelGEMBuffer.hpp"
#include "MyIntelVCS.h"
#include "MyIntelNV12Planner.h"
#include "myintel_milestone_b.h"

/* 2.0.224: early-boot progress marker. Written to NVRAM + IOLog at every
 * startup phase so a hard-locked boot (display mode hangs before logd)
 * can be diagnosed after a forced power-off: reboot safe, then run
 * `nvram myintelgpu-progress` to see the last phase reached. */
extern void mygpuProgress(const char *tag);

/* Forward declaration for ring struct — full definition in MyIntelRing.hpp */
struct MyIntelRing;
struct MyIntelRingCallbacks;
class MyIntelVCSClient;

#pragma mark - Constants & Register Offsets

/*
 * ─────────────────────────────────────────────
 * PCI Device IDs —
 * ─────────────────────────────────────────────
 * Ice Lake (macOS — last Intel iGPU generation with native driver, Gen11)
 *    Device IDs (i915 pciids.h INTEL_ICL_IDS):
 *                0x8A50–0x8A5C (Port F), 0x8A70, 0x8A71,
 *                0x8A51, 0x8A5D
 *
 * Alder Lake ()
 *    Device IDs: 0x4680 (ADL-S GT1), 0x468B (ADL-P GT1),
 *                0x4691 (ADL-P GT2), 0x4692 (ADL-S GT2)
 * ─────────────────────────────────────────────
 */

#define ADL_P_GT2_DEVICE_ID 0x4691 /* Alder Lake-P GT2 () */
/* Ice Lake LP GT2 (ICL) — identity for the fake-Gen11 path; list mirrors
 * i915 INTEL_ICL_IDS. This kext ships for RPL-U (A7AC) only. */
#define ICL_LP_GT2_DEVICE_ID 0x8A56 /* Ice Lake LP GT2 () */

/*
 * Client task types — submitClientTaskViaRing() contract (selector 3,
 * scalarInput[1]; packetData = scalarInput[2]). Identifies the staged
 * batch so the ring can log/route pending work (future engines: media,
 * blitter). kMyIntelTaskTypeWriteMagic = proof batch (SDI magic + LRI
 * CS_GPR0 + SRM readback); packetData = u64 magic, 0 = default.
 */
enum {
    kMyIntelTaskTypeWriteMagic = 0, /* SDI magic + LRI CS_GPR0 + SRM readback (RCS) */
    kMyIntelTaskTypeBcsBlit,        /* BCS FAST_COPY page copy (routes to fRingBCS) */
    kMyIntelTaskTypeMiMath,         /* RCS MI_MATH(4) GPR ALU proof */
    kMyIntelTaskTypePipeControl,    /* RCS PIPE_CONTROL flush proof */
    kMyIntelTaskTypeBreadcrumb,     /* RCS Hardware Breadcrumb Seqno write */
    kMyIntelTaskTypeBcsCopyRect,    /* BCS arbitrary-rect XY_FAST_COPY_BLT (sel 25) */
    kMyIntelTaskTypeRcsFenceStore,  /* RCS empty batch: MI_STORE magic to client fence (sel 0x200) */
    kMyIntelTaskTypeRcsFill,        /* RCS real-pixel fill + fence (Milestone B) */
    kMyIntelTaskTypeBcsColorFill,   /* BCS XY_COLOR_BLT solid fill (sel 26) */
    kMyIntelTaskTypeRawBatch,       /* RCS raw client batch: ring jumps into caller GEM (sel 29).
                                     * Appended (not 5) on purpose: 5 is already Breadcrumb in the
                                     * deployed ABI and renumbering would silently break every
                                     * existing userspace caller. */
    kMyIntelTaskTypeCount
};

struct MyIntelMilestoneBParams {
    uint32_t width;
    uint32_t height;
    uint32_t color0;
    uint32_t color1;
    uint32_t pattern;
    uint32_t flags;
    uint32_t fenceMagic;
    uint32_t timeoutMs;
};

/*
 * MMIO Register Address Engine Base
 * ──────────────────────────────────────────
 * Ice Lake (GEN11) Alder Lake (GEN12+)
 * (same offsets on ICL — GEN11 media bases == GEN12)
 * RCS0 = 0x02000 RCS0 = 0x02200 ← !
 * VCS0 = 0x1C0000 VCS0 = 0x1c0000 ()
 * BCS0 = 0x22000 BCS0 = 0x22000 ()
 * VECS0 = 0x1C8000 VECS0 = 0x1c8000 ()
 * VCS1 = 0x1C4000 (BSD2) VCS1 = 0x1d0000 (BSD3 slot)
 *    VCS2 = N/A                       VCS2 = —
 *    CCS0 = N/A                       CCS0 = 0x1a000
 *
 * : intel_engine_cs.c __engine_mmio_base()
 *           i915_pci.c  ENGINE_*_MMIO_BASE macros
 * ──────────────────────────────────────────
 */
#define RCS0_BASE_REAL \
    0x02000 /* Render — RENDER_RING_BASE=0x2000 on ALL gens incl Gen12 (i915_reg.h; mmio_bases entry graphics_ver=1). \
               Was wrongly 0x2200 (DKL PHY reg, not an engine). */
#define RCS0_BASE_FAKE 0x02000

#define VCS0_BASE_REAL 0x1C0000 /* Video Decode Gen11/Gen12+ () */
#define VCS0_BASE_FAKE 0x1C0000  /* Ice Lake () — same offset as Gen12 */
#define VCS2_BASE_REAL 0x1D0000 /* Second enumerated RPL-U VDBOX (i915 VCS2) */

#define BCS0_BASE_REAL 0x22000 /* Blitter — */
#define BCS0_BASE_FAKE 0x22000

#define VECS0_BASE_REAL 0x1C8000 /* Video Encode Gen11/Gen12+ () */
#define VECS0_BASE_FAKE 0x1C8000  /* Ice Lake () — same offset as Gen12 */

/*
 * Cursor Register Base —
 * ──────────────────────────────────────────
 * Ice Lake (IVB-style) Alder Lake:
 * Pipe A CURBASE = 0x70080 Pipe A CURBASE = 0x70080 ()
 * Pipe B CURBASE = 0x71080 Pipe B CURBASE = 0x71080 ()
 * Pipe C CURBASE = 0x72080 Pipe C CURBASE = 0x72080 ()
 * Pipe D CURBASE = 0x73080 ()
 * (ICL has no pipe D — Pipe D entry is disabled)
 * ──────────────────────────────────────────
 */
#define CURSOR_A_FAKE 0x70080
#define CURSOR_A_REAL 0x70080

#define CURSOR_B_FAKE 0x71080 /* Ice Lake () — IVB-style, same as Gen12 */
#define CURSOR_B_REAL 0x71080 /* ! */

#define CURSOR_C_FAKE 0x72080
#define CURSOR_C_REAL 0x72080

#define CURSOR_D_FAKE 0x73080 /* ADL/RPL only — no pipe D on ICL */
#define CURSOR_D_REAL 0x73080

/*
 * ─────────────────────────────────────────────
 *  Display Register Bases — ICL (Gen11) vs RPL (Gen12.2)
 * ─────────────────────────────────────────────
 *  Pipe/Plane registers:
 *    Pipe A: 0x70000 (same on both)
 *    Pipe B: 0x71000 (same)
 *    Pipe C: 0x72000 (same)
 *
 *  Transcoder registers:
 *    TRANS_A: 0x60000 (same)
 *    TRANS_B: 0x61000 (same)
 *    TRANS_C: 0x62000 (same)
 *
 *  DDI Buffer registers:
 *    DDI A: 0x64000 (same)
 *    DDI B: 0x64100 (same)
 *
 * PCH (South Display) — !
 *    ICL: PCH registers at 0x48000-0x48FFF (CNP PCH — same window as CFL)
 *    RPL: PCH registers at 0xCxxxx (MMIO space, TGP family, different base)
 *
 *  Reference: intel_display_regs.h, i915_reg.h
 * ─────────────────────────────────────────────
 */
#define TRANSCODER_A_BASE 0x60000
#define TRANSCODER_B_BASE 0x61000
#define TRANSCODER_C_BASE 0x62000

#define PIPE_A_BASE 0x70000
#define PIPE_B_BASE 0x71000
#define PIPE_C_BASE 0x72000

/* Plane registers (per pipe) */
#define PLANE_A_BASE 0x70100 /* Pipe A primary plane */
#define PLANE_B_BASE 0x71100 /* Pipe B primary plane */
#define PLANE_C_BASE 0x72100 /* Pipe C primary plane */

/* Plane register offsets (SKL+ universal plane layout, relative to
 * PLANE_A_BASE).  VERIFIED on this RPL via gem_test ReadMMIO:
 *   PLANE_CTL_1A 0x70180, PLANE_STRIDE_1A 0x70188, PLANE_SIZE_1A 0x70190,
 *   PLANE_SURF_1A 0x7019C, PLANE_SURFLIVE 0x701AC.
 * Reference: i915 intel_display_reg_defs.h skl_plane_regs. */
#define PLANE_CTL_OFFSET 0x80      /* PLANE_CTL (+0x80) */
#define PLANE_STRIDE_OFFSET 0x88   /* PLANE_STRIDE (+0x88) */
#define PLANE_SIZE_OFFSET 0x90     /* PLANE_SIZE (+0x90) */
#define PLANE_SURF_OFFSET 0x9C     /* PLANE_SURF (+0x9C) — GGTT scanout */
#define PLANE_SURFLIVE_OFFSET 0xAC /* PLANE_SURFLIVE (+0xAC) — hw latched */

/* PLANE_CTL bits (intel_display_reg_defs.h) */
#define PLANE_CTL_ENABLE (1U << 31) /* _PLANE_CTL_ENABLE */

/* NV12 multi-plane scanout registers (skl_universal_plane_regs.h, pipe A
 * plane 1; offsets relative to PLANE_A_BASE 0x70100):
 *   _PLANE_COLOR_CTL_1_A 0x701cc, _PLANE_OFFSET_1_A 0x701a4,
 *   _PLANE_AUX_DIST_1_A 0x701c0, _PLANE_AUX_OFFSET_1_A 0x701c4,
 *   _PLANE_NV12_BUF_CFG_1_A 0x70278. */
#define PLANE_OFFSET_OFFSET 0xA4     /* PLANE_OFFSET (Y plane x/y)   */
#define PLANE_AUX_DIST_OFFSET 0xC0   /* PLANE_AUX_DIST (UV-off − Y-off) */
#define PLANE_AUX_OFFSET_OFFSET 0xC4 /* PLANE_AUX_OFFSET (UV plane x/y) */
#define PLANE_COLOR_CTL_OFFSET 0xCC  /* PLANE_COLOR_CTL (GLK+)        */

/* PLANE_CTL format field — Gen12 is ICL+ so the field is [27:23], but the
 * shift-24 based NV12 value (bit23==0) maps identically. */
#define PLANE_CTL_FORMAT_MASK (0x1FU << 23) /* PLANE_CTL_FORMAT_MASK_ICL */
#define PLANE_CTL_FORMAT_NV12 (1U << 24)    /* REG_FIELD_PREP(SKL, 1) */
#define PLANE_CTL_TILED_MASK (7U << 10)     /* PLANE_CTL_TILED_MASK  */
#define PLANE_CTL_TILED_Y (4U << 10)        /* PLANE_CTL_TILED_Y     */

/* PLANE_COLOR_CTL bits (skl_universal_plane_regs.h:252-265) */
#define PLANE_COLOR_YUV_RANGE_CORRECTION_DISABLE (1U << 28)
#define PLANE_COLOR_CSC_MODE_MASK (7U << 17)
#define PLANE_COLOR_CSC_MODE_YUV709_TO_RGB709 (2U << 17)
#define PLANE_COLOR_PLANE_GAMMA_DISABLE (1U << 13)

/* DDI (Digital Display Interface) */
#define DDI_A_BASE 0x64000
#define DDI_B_BASE 0x64100
#define DDI_C_BASE 0x64200

/*
 * eDP Panel Power Sequencing — TGL/ADL/RPL (ICL+):
 *   intel_pps_regs.h: PPS_BASE 0x61200, _PP_STATUS 0x61200,
 *   _PP_CONTROL 0x61204, _PP_ON_DELAYS 0x61208, _PP_OFF_DELAYS 0x6120C,
 *   _PP_DIVISOR 0x61210.  (Old CNP PCH offsets 0xC50/0xC54/0xC58/0xC60/0xC64
 *   are wrong for Gen12 — reads return 0.)
 */
/* PCH-split PPS base (intel_pps_regs.h:14 PCH_PPS_BASE 0xC7200;
 * _MMIO_PPS = mmio_base - 0x61200 + reg). The north offsets 0x61200+
 * are VIDEO_DIP on ADL-P — the old defines pointed there. */
#define PP_STATUS 0xC7200
#define PP_CONTROL 0xC7204
#define PP_ON_DELAYS 0xC7208
#define PP_OFF_DELAYS 0xC720C
#define PP_DIVISOR 0xC7210
#define PP_STATUS_ON_BIT (1U << 31)         /* PP_ON */
#define PANEL_POWER_ON_BIT (1U << 0)        /* PANEL_POWER_ON */
#define PANEL_POWER_RESET_BIT (1U << 1)     /* PANEL_POWER_RESET */
#define PANEL_UNLOCK_REGS_VAL (0xABCDU << 16) /* PANEL_UNLOCK_REGS */
/* PP_STATUS sequencer fields (intel_pps_regs.h) for textbook waits:
 * IDLE_ON = PP_ON|SEQ_NONE|ON_IDLE, IDLE_OFF = !PP_ON|SEQ_NONE,
 * IDLE_CYCLE = !PP_ON|SEQ_NONE|!CYCLE_DELAY|OFF_IDLE. */
#define PP_SEQUENCE_MASK (0x3U << 28)             /* bits 29:28, NONE = 0 */
#define PP_CYCLE_DELAY_ACTIVE_BIT (1U << 27)      /* PP_CYCLE_DELAY_ACTIVE */
#define PP_SEQUENCE_STATE_MASK 0xFU               /* bits 3:0 */
#define PP_SEQ_STATE_OFF_IDLE 0x0U
#define PP_SEQ_STATE_ON_IDLE 0x8U
#define EDP_FORCE_VDD_BIT (1U << 3)               /* PP_CONTROL EDP_FORCE_VDD */
#define EDP_BLC_ENABLE_BIT (1U << 2)              /* PP_CONTROL EDP_BLC_ENABLE */

/* Backlight — !
 *  ICL:  0x48250 (CNP PCH backlight — same offset as CFL)
 *  RPL:  0xC8250 (different offset in display MMIO)
 */
#define ICL_BLC_PWM_CTL 0x48250 /* Ice Lake (CNP PCH) backlight */
#define RPL_BLC_PWM_CTL 0xC8250 /* Raptor Lake backlight (BXT_BLC_PWM_CTL1) */
#define RPL_BLC_PWM_FREQ_CTL 0xC8254 /* BXT_BLC_PWM_FREQ1 = max duty (pwm_level_max) */
#define RPL_BLC_PWM_DATA 0xC8258     /* BXT_BLC_PWM_DUTY1 = duty level */

/*
 * CDCLK Control —
 *  ICL:  CDCLK_CTL = 0x46000
 *  TGL:  CDCLK_CTL = 0x46000  (intel_display_regs.h:2769)
 */
#define CDCLK_CTL 0x46000
#define CDCLK_FREQ_SEL_MASK 0x0C000000 /* TGL: REG_GENMASK(27,26) */

/* DPLL — completely different architecture */
/* ICL: DPLL_CFGCR*, combo PLL regs (ICL+ combo PLL architecture) */
/* TGL: ICL+ combo PLL regs (intel_display_regs.h) */
#define DPLL0_CFGCR0 0x164284      /* TGL: _TGL_DPLL0_CFGCR0 */
#define DPLL0_CFGCR1 0x164288      /* TGL: _TGL_DPLL0_CFGCR1 */
#define DPLL0_ENABLE 0x46010       /* TGL: ICL_DPLL_ENABLE(0) = _DPLL0_ENABLE */
#define DPLL_ENABLE_BIT (1U << 31) /* PLL enable request */
#define DPLL_LOCK_BIT (1U << 30)   /* PLL locked status (i915 DPLL_ENABLE) */

/* CDCLK PLL (Gen12) — must be enabled before CDCLK_CTL is accessible */
#define CDCLK_PLL_ENABLE 0x46070 /* TGL: CDCLK_PLL_ENABLE */
#define CDCLK_PLL_ENABLE_BIT (1U << 31)
#define CDCLK_PLL_LOCK_BIT (1U << 30)

/*
 * Display Power Wells (Gen12 TGL/ADL/RPL — i915 HSW_PWR_WELL_CTL + ICL DDI/AUX)
 * Reference: i915 i915_reg.h (HSW_PWR_WELL_CTL1 0x45400 BIOS / CTL2 0x45404 DRIVER),
 *   libgfxinit ADL per-pipe PW_A (idx 5: REQ bit11 / STATE bit10),
 *   PG2/PW2 (idx 1: REQ bit3 / STATE bit2).
 * Formula: REQ(idx) = 0x2 << (idx*2), STATE(idx) = 0x1 << (idx*2).
 */
#define HSW_PWR_WELL_CTL1 0x45400 /* BIOS request */
#define HSW_PWR_WELL_CTL2 0x45404 /* DRIVER request — we program this */
#define HSW_PWR_WELL_CTL3 0x45408
#define HSW_PWR_WELL_CTL4 0x4540C
#define PWR_WELL_REQ(idx) (0x2U << ((idx) * 2))
#define PWR_WELL_STATE(idx) (0x1U << ((idx) * 2))
#define PWR_WELL_IDX_PW1 0            /* PW1: owns PIPE_A/transcoder/DDI_A/FBC on TGL/ADL-P */
#define PWR_WELL_IDX_PW2 1            /* PG2: REQ bit3 / STATE bit2 */
#define PWR_WELL_IDX_PW_A 5           /* ADL/RPL per-pipe PW_A: REQ bit11 / STATE bit10 */
#define ICL_PWR_WELL_CTL_AUX2 0x45444 /* AUX DRIVER */
#define ICL_PWR_WELL_CTL_DDI2 0x45454 /* DDI DRIVER */
#define PWR_WELL_IDX_DDI_A 0          /* DDI/AUX A: REQ bit1 / STATE bit0 */

/*
 * DDI Buffer Translation (Gen9 only on Intel; see note below)
 * Reference: i915 i915_reg.h — DDI_BUF_TRANS_A 0x64E00, B 0x64E60,
 *   LO(port,i) = base + i*8, HI = base + i*8 + 4.
 * NOTE: old code defined DDI_BUF_TRANS_A as enum 0x00 (trans-select index),
 * NOT an MMIO offset — writing to offset 0x00 is dropped by HW and reads
 * back 0x00000000. Fixed here.
 *
 * Gen12 note (verified from local i915 source intel_ddi.c):
 *   has_buf_trans_select() = DISPLAY_VER < 10 && !broxton.
 *   i915 does NOT program DDI_BUF_TRANS on ICL/ADL/RPL. On Gen12 the
 *   combo PHY swing/pre-emphasis lives in ICL_PORT_TX_DW2/4/5/7 at
 *   combo PHY A base 0x162000 (see below). We keep this define for
 *   read-only / same-value RMW probing only — never overwrite BIOS
 *   PHY config with Gen9 HSW values.
 */
#define DDI_BUF_TRANS_A_BASE 0x64E00
#define DDI_BUF_TRANS_B_BASE 0x64E60
#define DDI_BUF_TRANS_LO(base, i) ((base) + (i) * 8)
#define DDI_BUF_TRANS_HI(base, i) ((base) + (i) * 8 + 4)

/*
 * Gen12 Combo PHY A (ICL/ADL/RPL eDP on DDI A)
 * Reference: local i915 intel_combo_phy_regs.h — _ICL_COMBOPHY_A = 0x162000
 *   TX_DW5_GRP = base + 0x680 + 4*5  (swing/demux group)
 *   TX_DW2_LN0 = base + 0x880 + 4*2  (lane-0 vswing/pre-emphasis)
 * Gen12 programs signal levels here via icl_ddi_combo_vswing_program —
 * not via DDI_BUF_TRANS (0x64E00). These are BIOS/GOP-owned; read-only probe.
 */
#define ICL_COMBOPHY_A_BASE 0x162000
#define ICL_PORT_TX_DW5_GRP_A (ICL_COMBOPHY_A_BASE + 0x680 + 4 * 5) /* 0x162694 */
#define ICL_PORT_TX_DW2_LN0_A (ICL_COMBOPHY_A_BASE + 0x880 + 4 * 2) /* 0x162888 */

/*
 * PCH (South Display) translation
 * ICL PCH display registers 0x48000-0x48FFF (CNP PCH)
 * RPL PCH display registers 0xC8000-0xC8FFF (TGP PCH)
 */
#define PCH_DISPLAY_BASE_FAKE 0x48000
#define PCH_DISPLAY_BASE_REAL 0xC8000
#define PCH_DISPLAY_WINDOW 0x1000

/*
 * Kernel Virtual Address Boundary
 *
 * x86_64 macOS: kernel virtual addresses 0xffffff8000000000
 * ( fRegs (BAR0 mapping) kernel space
 * 0x2000 VMware virtual GPU BAR0)
 */
#define kMinKernelVA 0xFFFFFF80000000ULL
#define kMaxKernelVA 0xFFFFFFFFFFFFFFFFULL

/* v3.3.4: fEngineLock canary magic — see getEngineLock() in the class body.
 * Distinct values so a short/overlapping corruption is caught on both sides. */
#define MYINTEL_ENGINE_LOCK_MAGIC_BEFORE 0x454C4365u /* "ELCe" — before-side canary */
#define MYINTEL_ENGINE_LOCK_MAGIC_AFTER 0x6C4F636Bu  /* "lOCk" — after-side canary */

/*
 * Register Offsets
 */
#define GMD_ID_GRAPHICS \
    0xD8C /* Graphics Media Device ID register \
( Gen12+ / Meteor Lake) \
             read32(0xD8C) → ver/release */
#define GMD_ID_DISPLAY \
    0x510A0 /* Display IP version (MTL+) \
verify display gen */

#ifndef FB_MAX_CRTC
#define FB_MAX_CRTC 3
#endif

#define GEN11_GT_INTR_DW0 0x44074 /* GT Interrupt DW0 (shared) */
#define GEN11_RENDER_COPY_INTR_ENABLE 0x190030
#define GEN11_VCS_VECS_INTR_ENABLE 0x190034
#define GEN11_RCS0_RSVD_INTR_MASK 0x190090
#define GEN11_BCS_RSVD_INTR_MASK 0x1900A0
#define GEN11_VCS0_VCS1_INTR_MASK 0x1900A8
#define GEN11_VCS2_VCS3_INTR_MASK 0x1900AC
#define GEN11_VECS0_VECS1_INTR_MASK 0x1900D0
#define GEN11_GFX_MSTR_IRQ 0x190010

/* Gen11+ SQR / Execlist Submission */
#define RING_EXECLIST_SQ_CONTENTS_OFF 0x510
#define RING_EXECLIST_CONTROL_OFF 0x550
#define EL_CTRL_LOAD (1U << 0)

/* Forcewake (Gen12/RPL) */
#define FORCEWAKE_RENDER_GEN9 0xA278
#define FORCEWAKE_MEDIA_GEN9 0xA270
#define FORCEWAKE_ACK_RENDER_GEN9 0xD84
#define FORCEWAKE_ACK_MEDIA_GEN9 0xD88
#define FORCEWAKE_MT 0xA188
#define FORCEWAKE 0xA18C
#define FORCEWAKE_KERNEL (1U << 0)
#define FORCEWAKE_KERNEL_FALLBACK (1U << 1)

/*
 * GT RPS (i915 intel_mchbar_regs.h + intel_gt_regs.h + intel_rps.c)
 *
 * Gen12 host RPS path — used when GuC submission/SLPC is not active.
 * Frequencies in GEN6_RP_STATE_CAP are 50 MHz units; GEN10_FREQ_INFO_REC
 * carries RP1/RPe in the same units. i915 multiplies them by
 * GEN9_FREQ_SCALER (3) to get 16.67 MHz "hw units", then converts to MHz
 * with DIV_ROUND_CLOSEST(hw * 50, 3) (intel_gpu_freq).
 */
#define GEN6_RPNSWREQ 0xA008
#define GEN9_FREQUENCY(val) ((uint32_t)(val) << 23)
#define GEN6_RP_CONTROL 0xA024
#define GEN6_RP_MEDIA_HW_NORMAL_MODE (2U << 9)
#define GEN6_RP_MEDIA_IS_GFX (1U << 8)
#define GEN6_RP_ENABLE (1U << 7)
#define GEN6_RP_UP_BUSY_AVG (2U << 3)
#define GEN6_RP_DOWN_IDLE_AVG (2U << 0)
#define GEN6_RP_UP_THRESHOLD 0xA02C
#define GEN6_RP_DOWN_THRESHOLD 0xA030
#define GEN6_RP_UP_EI 0xA068
#define GEN6_RP_DOWN_EI 0xA06C
#define GEN6_RP_IDLE_HYSTERSIS 0xA070
#define GEN6_PMINTRMSK 0xA168
#define GEN6_RP_STATE_CAP 0x145998     /* MCHBAR_MIRROR_BASE_SNB (0x140000) + 0x5998 */
#define GEN10_FREQ_INFO_REC 0x145EF0   /* MCHBAR_MIRROR_BASE_SNB (0x140000) + 0x5ef0 */
#define GEN12_RPSTAT1 0x1381B4
#define GEN12_CAGF_SHIFT 11
#define GEN12_CAGF_MASK (0x1FFU << GEN12_CAGF_SHIFT)
#define GEN11_GPM_WGBOXPERF_INTR_ENABLE 0x19003C
#define GEN11_GPM_WGBOXPERF_INTR_MASK 0x1900EC
#define GEN11_PM_INTR_UPPER_SHIFT 16

/* Power Well (Gen9+) — gt/intel_gt_regs.h:870-875, gt/intel_rc6.c */
#define GEN9_PG_ENABLE 0xA210
#define GEN9_RENDER_PG_ENABLE (1U << 0)
#define GEN9_MEDIA_PG_ENABLE (1U << 1)
#define GEN11_MEDIA_SAMPLER_PG_ENABLE (1U << 2)   /* GEN11_MEDIA_SAMPLER_PG_ENABLE */
#define VDN_HCP_POWERGATE_ENABLE(n) (1U << (3 + 2 * (n))) /* VDBOX HCP PG, per instance */
#define VDN_MFX_POWERGATE_ENABLE(n) (1U << (4 + 2 * (n))) /* VDBOX MFX PG, per instance */
#define GEN9_PWRGT_DOMAIN_STATUS 0xA2A0

/*
 * GEN12_RCU_MODE (0x14800) — gt/intel_gt_regs.h:1423-1425.
 * Textbook writes it ONLY as a masked-field enable and ONLY when a CCS
 * engine exists: xehp_enable_ccs_engines() returns early when
 * CCS_MASK(gt)==0, and ccs_engine_wa_mode() is DG2-only. adl_p_info
 * (RPL-U 0xA7AC) platform_engine_mask = RCS0|BCS0|VECS0|VCS0|VCS2 has
 * NO CCS, so on this silicon the register must stay untouched — defines
 * kept so the masked form is ready and the N/A is explicit, NOT written.
 */
#define GEN12_RCU_MODE 0x14800
#define GEN12_RCU_MODE_CCS_ENABLE (1U << 0)
#define XEHP_RCU_MODE_FIXED_SLICE_CCS_MODE (1U << 1)

/* RING_CTL additional bits */
#define RING_WAIT (1U << 11)
#define RING_WAIT_SEMAPHORE (1U << 10)
#define RING_NR_PAGES_MASK 0x001FF000

#define GFX_FLSH_CNTL_GEN6 \
    0x101008 /* GGTT TLB Invalidate Register \
                  VERIFIED i915 gt/intel_gt_regs.h:1475 \
                  = 0x101008 (NOT 0x10100 — the old \
                  value dropped the trailing 8) */
#define GFX_FLSH_CNTL_EN \
    (1U << 0) /* i915 gt/intel_gt_regs.h:1476 — \
                  write 1 to trigger the invalidate; \
                  writing 0 is a NO-OP */

/*
 * Gen12 per-engine TLB invalidate registers — gt/intel_gt_regs.h:1046-1056,
 * gt/uc/intel_guc_reg.h:83, i915_perf_oa_regs.h:93; selection in
 * gt/intel_engine_cs.c intel_engine_init_tlb_invalidation(), use in
 * gt/intel_tlb.c mmio_invalidate_full().
 *   GEN12_GFX_TLB_INV_CR 0xCED8 (RCS)    GEN12_VD_TLB_INV_CR  0xCEDC (VCS)
 *   GEN12_VE_TLB_INV_CR  0xCEE0 (VECS)   GEN12_BLT_TLB_INV_CR 0xCEE4 (BCS)
 *   GEN12_GUC_TLB_INV_CR 0xCEE8 (GuC)    GEN12_OA_TLB_INV_CR  0xCEEC (OA)
 * On GRAPHICS_VER_FULL >= 12.55 (XeHP-class) the SAME offsets are MCR_REGs
 * (below that, incl. RPL-U/adl_p at 12.00, they are plain MMIO)
 * (xehp_regs table): writes go through GEN8_MCR_SELECTOR multicast, and
 * VD/VE requests are REG_MASKED_FIELD_ENABLE(BIT(instance)) while
 * GFX/BLT requests are the plain BIT(instance). The Gen8/9/11 addresses
 * (GEN8_RTCR/M1TCR/VTCR/BTCR) must NEVER be used on Gen12.
 * GFX_FLSH_CNTL_GEN6 above stays the GGTT TLB flush — a different register.
 */
#define GEN12_GFX_TLB_INV_CR 0xCED8
#define GEN12_VD_TLB_INV_CR 0xCEDC
#define GEN12_VE_TLB_INV_CR 0xCEE0
#define GEN12_BLT_TLB_INV_CR 0xCEE4
#define GEN12_GUC_TLB_INV_CR 0xCEE8
#define GEN12_GUC_TLB_INV_CR_INVALIDATE (1U << 0)
#define GEN12_OA_TLB_INV_CR 0xCEEC
#define PGTBL_ER_REG 0x2024 /* gt error register, i915_reg.h PGTBL_ER — cleared on GT reset */

/*
 * GGTT Hardware Init Registers (Gen8+)
 *
 * Reference: Linux i915 — drivers/gpu/drm/i915/gt/intel_ggtt.c
 *   gen8_gmch_probe() / gen8_get_total_gtt_size() / ggtt_probe_common()
 *
 * SNB_GMCH_CTRL (PCI config 0x50, 16-bit):
 *   bits [7:6] (BDW_GMCH_GGMS, 2-bit) = GTT PTE storage size:
 *      0 = invalid, 1..3 → size = (1 << ggms) MB (EXPONENTIAL)
 *   e.g. ggms=3 → 8MB PTE array → 8MB/8 = 1M PTE entries
 *
 *   ⚠️ MASK IS 0x3, NOT 0x7 — bit 8 is the LSB of the GMS (stolen
 *   memory) field (BDW_GMCH_GMS_SHIFT=8). Using 0x7 reads that bit,
 *   so an odd GMS value doubles/corrupts the reported GTT size.
 *   Matches Linux: include/drm/intel/i915_drm.h BDW_GMCH_GGMS_MASK 0x3.
 *
 * GSM base (GTT Stolen Memory page table array):
 *   Gen8+: GTTMMADR (BAR0) is 16MB; GTTADR starts at 8MB offset
 *   phys_gsm = pci_resource_start(GTTMMADR_BAR) + gen6_gttadr_offset()
 *            = BAR0 phys + (16MB / 2) = BAR0 phys + 0x800000
 *
 * Each PTE = 64-bit (8 bytes) on Gen8+.
 * fGttTotal (entries) = gtt_size_bytes / sizeof(gen8_pte_t).
 */
#define SNB_GMCH_CTRL 0x50     /* PCI config: GMCH Graphics Control (16-bit) */
#define BDW_GMCH_GGMS_SHIFT 6  /* GGMS field shift */
#define BDW_GMCH_GGMS_MASK 0x3 /* GGMS field mask (2 bits — per i915, NOT 0x7) */
#define BDW_GMCH_GMS_SHIFT 8   /* GMS (stolen) field shift — must not be read by GGMS */
#define BDW_GMCH_GMS_MASK \
    0xFF /* GMS field mask (8 bits, bits [15:8]) — i915 GMS_MASK REG_GENMASK(15,8); gvt BDW_GMCH_GMS_MASK 0xff */
#define GEN6_DSMBASE 0x1080C0                 /* Stolen DRAM base (Gen8+; i915 GEN6_DSMBASE) */
#define GEN11_BDSM_MASK 0xFFFFFFFFFFF00000ULL /* bits [63:20] — i915 GEN11_BDSM_MASK */
#define GEN8_GTTADR_OFFSET 0x800000           /* GTT page table offset inside 16MB GTTMMADR */
#define GEN8_GTTADR_BAR0_SIZE 0x1000000       /* Gen8+ GTTMMADR (BAR0) total size = 16MB */
#define GGTT_PTE_SIZE 8                       /* gen8_pte_t = 8 bytes */

/*
 * Phase 6 — Power Management Registers (Xe / Raptor Lake)
 *
 *  Registers extracted from xe_gt_regs.h, xe_force_wake.c, xe_gt_idle.c
 *  for Gen12.2 (Raptor Lake) GPU power management.
 *
 *  Three layers:
 *    1. Force Wake — wake GT domain before register access during RC6
 *    2. RC6 (Render Standby) — deep GPU idle state for power saving
 *    3. Display Panel Power — eDP VDD/BL enable sequencing
 */

/* Force Wake — must be accessed before any GT register when in RC6 */
#define FORCEWAKE_GT 0xA188         /* Request: write to wake GT domain (Gen9+: FORCEWAKE_GT_GEN9) */
#define FORCEWAKE_ACK_GT 0x130044   /* Acknowledge: read to confirm wake (FORCEWAKE_ACK_GT_GEN9) */
#define FORCEWAKE_RENDER 0xA278     /* Request: RENDER domain — guards RCS ring regs (Gen9+: FORCEWAKE_RENDER_GEN9) */
#define FORCEWAKE_ACK_RENDER 0x0D84 /* Acknowledge: RENDER domain (FORCEWAKE_ACK_RENDER_GEN9) */
#define FORCEWAKE_MEDIA \
    0xA270 /* Gen9/10 ONLY — NO single MEDIA domain on Gen11+ (per-VDBOX/VEBOX instead); DO NOT USE here */
#define FORCEWAKE_ACK_MEDIA 0x0D88 /* Acknowledge: MEDIA domain (FORCEWAKE_ACK_MEDIA_GEN9) */

/*
 * Gen11+ media forcewake domains — one per VDBOX / VEBOX engine.
 * Reference: i915 gt/intel_gt_regs.h:917
 *   FORCEWAKE_MEDIA_VDBOX_GEN11(n)     = 0xA540 + n*4
 *   FORCEWAKE_MEDIA_VEBOX_GEN11(n)     = 0xA560 + n*4
 * and gt/intel_gt_regs.h:49
 *   FORCEWAKE_ACK_MEDIA_VDBOX_GEN11(n) = 0xD50  + n*4
 *   FORCEWAKE_ACK_MEDIA_VEBOX_GEN11(n) = 0xD70  + n*4
 *
 * n is the engine INSTANCE number, not the MMIO slot:
 *   VCS0  @0x1C0000 → n=0   VCS2 @0x1D0000 → n=2   VECS0 @0x1C8000 → n=0
 * i915 intel_uncore.c:1349 maps MMIO ranges accordingly:
 *   0x1C0000-0x1C3FFF → MEDIA_VDBOX0 · 0x1C8000-0x1CFFFF → MEDIA_VEBOX0
 *   0x1D0000-0x1D3FFF → MEDIA_VDBOX2
 * Without these, every register inside those ranges reads back 0.
 */
#define FORCEWAKE_MEDIA_VDBOX(n) (0xA540U + (uint32_t)(n) * 4U)
#define FORCEWAKE_ACK_MEDIA_VDBOX(n) (0x0D50U + (uint32_t)(n) * 4U)
#define FORCEWAKE_MEDIA_VEBOX(n) (0xA560U + (uint32_t)(n) * 4U)
#define FORCEWAKE_ACK_MEDIA_VEBOX(n) (0x0D70U + (uint32_t)(n) * 4U)

/* Force Wake domain bits (multicast) */
#define FW_BIT (1U << 0)   /* Bit 0 = request */
#define FW_MASK (1U << 16) /* Bit 16 = mask */

/* Force Wake timeout */
#define FW_ACK_TIMEOUT_US 50000      /* 50ms max wait for ACK */
#define FW_RETRY_MAX 5               /* 2.0.215: forcewake hard-retry rounds before failing */
#define FW_MEDIA_ACK_TIMEOUT_US 2000 /* 2ms per media domain (i915 media ACK is immediate when the well is on) */

/* RC6 (Render Standby) — GPU deep idle. gt/intel_gt_regs.h:785-855,
 * gt/intel_rc6.c gen11_rc6_enable() (Gen11+ thresholds, non-GuC-RC branch). */
#define RC_CONTROL 0xA090            /* RC6 enable/control */
#define RC_CTL_HW_ENABLE (1U << 31)  /* HW-managed RC6 */
#define RC_CTL_TO_MODE (1U << 28)    /* Target-override mode (gen8 path) */
#define RC_CTL_EI_MODE(x) ((uint32_t)(x) << 27) /* GEN6_RC_CTL_EI_MODE (gen11+ ctl) */
#define RC_CTL_RC6_ENABLE (1U << 18) /* Enable RC6 state */
#define RC_STATE 0xA094              /* Current RC state (read-only) */
#define GEN6_RC6_WAKE_RATE_LIMIT 0xA09C
#define GEN10_MEDIA_WAKE_RATE_LIMIT 0xA0A0
#define GEN6_RC_EVALUATION_INTERVAL 0xA0A8
#define RC_IDLE_HYSTERSIS 0xA0AC     /* Idle hysteresis timer */
#define RC_IDLE_HYST_VALUE 25        /* gen11_rc6_enable: 25 * 1280ns */
#define GEN6_RC_SLEEP 0xA0B0
#define GEN6_RC6_THRESHOLD 0xA0B8
#define GEN9_MEDIA_PG_IDLE_HYSTERESIS 0xA0C4
#define GEN9_RENDER_PG_IDLE_HYSTERESIS 0xA0C8
#define GUC_MAX_IDLE_COUNT 0xC3E4 /* gt/uc/intel_guc_reg.h:62 */

/* GT Core Status */
#define GT_CORE_STATUS_REG 0x138060 /* GT core C-state status */
#define GT_C0 0                     /* Active */
#define GT_C6 3                     /* Deepest idle */

/* GPU Reset */
#define GDRST_REG 0x941C           /* Graphics Domain Reset */
#define GDRST_GRDOM_FULL (1U << 0) /* Full GPU reset */

/*
 * GuC ownership / WOPCM lock probe — VERIFIED against i915 master
 * drivers/gpu/drm/i915/gt/uc/intel_guc_reg.h (2026):
 *   GUC_STATUS          0xC000
 *     bit0    GS_MIA_IN_RESET
 *     bits1-7 GS_BOOTROM_MASK   (7 bits, BOOTROM_SHIFT=1)
 *     bits8-15 GS_UKERNEL_MASK  (8 bits, UKERNEL_SHIFT=8)
 *     bits16-18 GS_MIA_MASK     (MIA_SHIFT=16)
 *     bits30-31 GS_AUTH_STATUS_MASK (0=?, 1=BAD, 2=GOOD)
 *   GUC_WOPCM_SIZE      0xC050   bit0 = GUC_WOPCM_SIZE_LOCKED
 *   DMA_GUC_WOPCM_OFFSET 0xC340  bit0 = GUC_WOPCM_OFFSET_VALID
 * If GuC is running + WOPCM locked, GuC owns the engines and
 * execlist submission through ELSP will be ignored by HW.
 */
#define GUC_STATUS_REG 0xC000
#define GS_MIA_IN_RESET (1U << 0)
#define GS_BOOTROM_SHIFT 1
#define GS_BOOTROM_MASK (0x7FU << GS_BOOTROM_SHIFT)
#define GS_UKERNEL_SHIFT 8
#define GS_UKERNEL_MASK (0xFFU << GS_UKERNEL_SHIFT)
#define GS_MIA_SHIFT 16
#define GS_MIA_MASK (0x07U << GS_MIA_SHIFT)
#define GS_AUTH_STATUS_SHIFT 30
#define GS_AUTH_STATUS_MASK (0x03U << GS_AUTH_STATUS_SHIFT)
#define GUC_WOPCM_SIZE_REG 0xC050
#define GUC_WOPCM_SIZE_LOCKED (1U << 0)
#define GUC_WOPCM_SIZE_SHIFT 12
#define GUC_WOPCM_SIZE_MASK (0xFFFFFU << GUC_WOPCM_SIZE_SHIFT)
#define DMA_GUC_WOPCM_OFFSET_REG 0xC340
#define GUC_WOPCM_OFFSET_VALID (1U << 0)
#define GUC_WOPCM_OFFSET_SHIFT 14
#define GUC_WOPCM_OFFSET_MASK (0x3FFFFU << GUC_WOPCM_OFFSET_SHIFT)
/* HuC loading-agent select occupies bits 1-2 of DMA_GUC_WOPCM_OFFSET (NOT DMA_CTRL).
 * i915 gt/uc/intel_guc_reg.h: HUC_LOADING_AGENT_VCR (0<<1) / _GUC (1<<1). */
#define HUC_LOADING_AGENT_VCR (0U << 1) /* VCR loads HuC (GuC not running) */
#define HUC_LOADING_AGENT_GUC (1U << 1) /* GuC loads HuC (GuC running) */

/*
 * WOPCM layout constants — i915 intel_wopcm.c / gt/uc/intel_uc.c (uc_init_wopcm_regs).
 * Computed for ADLP/RPLU (GuC 70 + HuC 7.9.3):
 *   GEN11_WOPCM_SIZE       = 2 MB
 *   ICL_WOPCM_HW_CTX_RESV  = 32K + 4K = 36K
 *   guc_wopcm_base = ALIGN(HuC_upload + RESERVED, 16K) = ALIGN(589632 + 16K, 16K) = 0x94000
 *   guc_wopcm_size = 2MB - 36K - base                                       = 0x163000
 * Written once by the GuC path before the firmware DMA; HuC inherits it.
 */
#define WOPCM_TOTAL_SIZE 0x200000
#define WOPCM_HW_CTX_RESERVED 0x9000
#define WOPCM_GUC_BASE_ADLP 0x94000
#define WOPCM_GUC_SIZE_ADLP 0x163000
#define WOPCM_OFFSET_ALIGN 0x4000

/*
 * HuC Firmware DMA Load Registers (GuC WOPCM DMA Engine)
 * Verified against i915 master: gt/uc/intel_guc_reg.h
 * Used by intel_uc_fw_upload() → uc_fw_xfer() to copy HuC fw from GGTT to WOPCM
 */
#define DMA_ADDR_0_LOW 0xC300              /* Source address low 32 bits (GGTT) */
#define DMA_ADDR_0_HIGH 0xC304             /* Source address high 32 bits */
#define DMA_ADDR_1_LOW 0xC308              /* Destination address low 32 bits (WOPCM) */
#define DMA_ADDR_1_HIGH 0xC30C             /* Destination address high 32 bits + space */
#define DMA_ADDRESS_SPACE_WOPCM (7U << 16) /* Dest space = WOPCM (bits 18:16 = 7) */
#define DMA_ADDRESS_SPACE_GTT (8U << 16)   /* Dest space = GGTT */
#define DMA_COPY_SIZE 0xC310               /* Transfer size in bytes */
#define DMA_CTRL 0xC314                    /* DMA control register */
#define HUC_UKERNEL (1U << 9)              /* HuC uKernel load mode */
#define START_DMA (1U << 0)                /* Start DMA transfer */
#define UOS_MOVE (1U << 4)                 /* UOS move (GuC) */

/* HuC Load Status Registers */
#define GEN11_HUC_KERNEL_LOAD_INFO 0xC1DC /* HuC kernel load info (Gen11+) */
#define HUC_LOAD_SUCCESSFUL (1U << 0)     /* HuC load completed successfully */
#define HUC_STATUS2 0xD3B0                /* HuC status 2 (legacy) */
#define HUC_FW_VERIFIED (1U << 7)         /* HuC firmware verified */

/*
 * GuC MMIO HXG channel — host→GuC messages go through GEN11_SOFT_SCRATCH(0..3)
 * and ring GEN11_GUC_HOST_INTERRUPT; GuC answers by writing a HXG response
 * header into scratch 0. (i915 gt/uc/intel_guc.c intel_guc_send_mmio and
 * abi/guc_messages_abi.h: ORIGIN host=0/guc=1<<31, TYPE request=0,
 * no_response_busy=3, response_failure=6, response_success=7.)
 */
#define GEN11_SOFT_SCRATCH(n) (0x190240 + 4 * (n))
#define GEN11_GUC_HOST_INTERRUPT 0x1901f0
#define GUC_SEND_TRIGGER (1U << 0)
#define INTEL_GUC_ACTION_AUTHENTICATE_HUC 0x4000
#define INTEL_GUC_ACTION_HOST2GUC_SELF_CFG 0x0508
#define INTEL_GUC_ACTION_HOST2GUC_CONTROL_CTB 0x4509
#define GUC_HXG_MSG_0_ORIGIN (1U << 31)
#define GUC_HXG_MSG_0_TYPE (0x7U << 28)
#define GUC_HXG_TYPE_NO_RESPONSE_BUSY (0x3U << 28)
#define GUC_HXG_TYPE_RESPONSE_SUCCESS (0x7U << 28)
#define GUC_HXG_TYPE_RESPONSE_FAILURE (0x6U << 28)
#define GUC_HXG_TYPE_NO_RESPONSE_RETRY (0x5U << 28)

/* GuC Self-Config KLV keys (abi/guc_klvs_abi.h) — CTB registration goes
 * through MMIO HOST2GUC_SELF_CFG; CONTROL_CTB enables the CTB afterwards. */
#define GUC_KLV_SELF_CFG_H2G_CTB_ADDR_KEY 0x0902
#define GUC_KLV_SELF_CFG_H2G_CTB_DESCRIPTOR_ADDR_KEY 0x0903
#define GUC_KLV_SELF_CFG_H2G_CTB_SIZE_KEY 0x0904
#define GUC_KLV_SELF_CFG_G2H_CTB_ADDR_KEY 0x0905
#define GUC_KLV_SELF_CFG_G2H_CTB_DESCRIPTOR_ADDR_KEY 0x0906
#define GUC_KLV_SELF_CFG_G2H_CTB_SIZE_KEY 0x0907
#define GUC_CTB_CONTROL_DISABLE 0
#define GUC_CTB_CONTROL_ENABLE 1

#define GUC_CTB_FORMAT_HXG 0
#define GUC_CTB_HDR_LEN 1
#define GUC_CTB_MSG_0_FENCE (0xFFFFU << 16)
#define GUC_CTB_MSG_0_FORMAT (0xFU << 12)
#define GUC_CTB_MSG_0_NUM_DWORDS (0xFFU << 0)

/* CTB blob layout in one GEM allocation (mirrors i915 intel_guc_ct_init):
 *   [0, 2048)     send descriptor (64 B used, padded to 2 KB)
 *   [2048, 4096)  recv descriptor
 *   [4096, 8192)  H2G command buffer (4 KB)
 *   [8192, 24576) G2H command buffer (16 KB) */
#define CTB_DESC_SIZE 2048
#define CTB_H2G_BUFFER_SIZE 4096
#define CTB_G2H_BUFFER_SIZE 16384
#define CTB_BLOB_SIZE (2 * CTB_DESC_SIZE + CTB_H2G_BUFFER_SIZE + CTB_G2H_BUFFER_SIZE)
#define CTB_H2G_DWORDS (CTB_H2G_BUFFER_SIZE / 4)

/*
 * GuC Firmware Load Registers (GuC WOPCM DMA path)
 * Verified against i915 master: gt/uc/intel_guc_reg.h (2026).
 * GuC is loaded by the same WOPCM DMA engine as HuC but with different
 * destination (0x2000), flags (UOS_MOVE), an RSA signature staged in
 * UOS_RSA_SCRATCH, and GUC_SHIM_CONTROL programmed before the DMA.
 */
#define GUC_SHIM_CONTROL 0xC064 /* GuC shim control (program before DMA) */
#define GUC_DISABLE_SRAM_INIT_TO_ZEROES (1U << 0)
#define GUC_ENABLE_READ_CACHE_LOGIC (1U << 1)
#define GUC_ENABLE_MIA_CACHING (1U << 2)
#define GUC_ENABLE_READ_CACHE_FOR_SRAM_DATA (1U << 9)
#define GUC_ENABLE_READ_CACHE_FOR_WOPCM_DATA (1U << 10)
#define GUC_ENABLE_MIA_CLOCK_GATING (1U << 15)
#define GUC_SHIM_CONTROL2 0xC068 /* GuC shim control 2 (IP 12.50+) */
#define GUC_ENABLE_DEBUG_REG (1U << 11)
#define GUC_IS_PRIVILEGED (1U << 29) /* WOPCM regs writable by i915 */
#define GSC_LOADS_HUC (1U << 30)
#define UOS_RSA_SCRATCH(i) (0xC200 + (i) * 4) /* RSA signature scratch (64 DW) */
#define UOS_RSA_SCRATCH_COUNT 64
#define GUC_HEADER_INFO 0xC014     /* GuC header info (bootrom key debug) */
#define GEN9_GT_PM_CONFIG 0x13816C /* GT PM config (GEN9_GT_PM_CONFIG) */
#define GT_DOORBELL_ENABLE (1U << 0)
/* GUC_STATUS.GS_UKERNEL / GS_BOOTROM completion codes (guc_errors_abi.h) */
#define GUC_LOAD_STATUS_READY 0xF0

/* Clock Gating */
#define MISCCPCTL_REG 0x9424            /* Misc Clock Power Control */
#define MISCCPCTL_PG_DISABLE (1U << 0)  /* Disable power gating (i915: MISCCPCTL_DISABLE_PG) */
#define DOP_CLOCK_GATE_RENDER (1U << 1) /* DOP clock gate for render */

/*
 * Gen12 (Xe-LP / RPL-U) GT + RCS workaround registers.
 * Addresses/values are copied 1:1 from Linux i915 7.0 (gt/intel_gt_regs.h,
 * gt/intel_engine_regs.h, gt/intel_workarounds.c) for the adl_p_info device
 * that describes 0xA7AC. Masked registers use the bspec convention:
 * upper 16 bits = write mask, lower 16 bits = value.
 */
#define GEN8_MCR_SELECTOR 0xFDC                    /* MCR steering (Gen11/12) */
#define GEN11_MCR_MULTICAST (1U << 31)             /* multicast write */
#define GEN10_DFR_RATIO_EN_AND_CHICKEN 0x9550       /* MCR */
#define GEN12_DFR_DISABLE (1U << 9)
#define GEN9_CS_DEBUG_MODE1 0x20EC
#define GEN8_ROW_CHICKEN2 0xE4F4                   /* MCR */
#define GEN10_SAMPLER_MODE 0xE18C                 /* MCR */
#define GEN11_INDIRECT_STATE_BASE_ADDR_OVERRIDE (1U << 0) /* gt/intel_gt_regs.h:1109 — general_render_compute_wa_init masked_en */
#define GEN9_ROW_CHICKEN4 0xE48C                  /* MCR */
#define GEN8_WM_CHICKEN2 0x5584                    /* MCR */
#define GEN12_WAIT_ON_DEPTH_STALL_DISABLE (1U << 5)
#define GEN7_FF_THREAD_MODE 0x20A0
#define GEN12_FF_TESSELATION_DOP_GATE_DISABLE (1U << 19)
#define GEN7_FF_SLICE_CS_CHICKEN1 0x20E0
#define RING_PSMI_CTL_RCS 0x2050                   /* RCS0 base 0x2000 + 0x50 */

/* PM Interrupt Mask */
#define PMINTRMSK_REG 0xA168        /* PM Interrupt Mask */
#define ARAT_EXPIRED_MASK (1U << 9) /* ARAT expired interrupt */

/*
 * Translation Window Engine
 * ( mask )
 */
#define ENGINE_WINDOW_SIZE 0x1000 /* Engine register block = 4KB */

#pragma mark - Translation Entry Structure

/*
 * RegisterTranslationEntry
 *
 * Dynamic Offset Translation:
 * macOS / register address A ( Ice Lake)
 * → translateTable[] offset Alder Lake
 *
 * :
 * 1. (address == fakeBase fakeBase + size)
 * 2. → return addr - fakeBase + realBase
 * 3. → return addr (pass-through)
 */
typedef struct {
    const char *name;    /* engine/component (debug) */
    uint32_t fakeBase;   /* MMIO base macOS (Ice Lake) */
    uint32_t realBase;   /* MMIO base (Alder Lake) */
    uint32_t windowSize; /* register ( 0x1000) */
    bool enabled;        /* / */
} RegisterTranslationEntry;

#pragma mark - MyIntelGPU Class

/*
 * MyIntelGPU : IOService
 *
 * Kext — :
 * 1. Probe/Start → 配对 IOPCIDevice
 *   2. PCI Config → setBusMaster, map BAR0 + BAR2
 * 3. MMIO Register Access → / Dynamic Translation
 *   4. GGTT Management → aperture + page table
 *   5. Memory Barrier → OSSynchronizeIO + CLFLUSH
 */
class MyIntelGPU : public IOService {
    OSDeclareDefaultStructors(MyIntelGPU)

        /*!
         * @brief IOUserClient bridge — MyIntelGPUClient needs read access
         * to private GGTT/aperture members (fGsm, fGttTotal, fApertureVA,
         * fApertureSize) to service GEM alloc/map selectors.
         */
        friend class MyIntelGPUClient;
    /* v3.3.4: VCS client walks provider rings + canary-guarded engine lock */
    friend class MyIntelVCSClient;

  public:
    inline uint32_t getFwGgttOffset() const { return fwGgttOffset; }
    inline void setFwGgttOffset(uint32_t v) { fwGgttOffset = v; }
    inline uint32_t getFwSize() const { return fwSize; }
    inline void setFwSize(uint32_t v) { fwSize = v; }
    inline bool isWopcmReady() const { return fWOPCMReady; }
    inline void setWopcmReady() { fWOPCMReady = true; }
    inline uint32_t getDeviceID() const { return fDeviceID; }
    uint32_t getMediaUserIrqCount(void) const { return fMediaUserIrqCount; }
    inline uint32_t getRevision() const { return fRevision; }
    inline uint32_t getGraphicsVer() const { return fGraphicsVer; }
    inline MyIntelGEMBuffer *getCtbBlob() const { return fCtbBlob; }
    inline void setCtbBlob(MyIntelGEMBuffer *b) { fCtbBlob = b; }
    inline MyIntelGEMBuffer *getGucAdsBlob() const { return fGucAdsBlob; }
    inline void setGucAdsBlob(MyIntelGEMBuffer *b) { fGucAdsBlob = b; }

    /*
     * ─────────────────────────────────────
     *  IOKit Lifecycle Methods
     * ─────────────────────────────────────
     */

    /*!
     * @brief provider (IOPCIDevice)
     *
     * i915_pci_probe():
     * - PCI device, enable memory space
     * - device ID
     * - translation table
     *
     * @param provider IOPCIDevice IOService
     * @return true device , false
     */
    virtual bool init(OSDictionary *dict) override;

    /*!
     * @brief Kext
     *
     * Pipeline ( i915_driver_mmio_probe → hw_probe):
     *    1. super::start()
     * 2. IOPCIDevice pointer
     *    3. PCI enable + bus master
     *    4. mapDeviceMemoryWithIndex(0) → BAR0 (MMIO registers)
     *    5. mapDeviceMemoryWithIndex(2) → BAR2 (Aperture/GMADR)
     * 6. Detect generation → translation table
     * 7. GGTT init
     *    8. registerService()
     *
     * @param provider IOPCIDevice IOService
     * @return true = success, false = fail
     */
    virtual bool start(IOService *provider) override;

    /*!
     * @brief Kext (unload / sleep)
     *
     *  Cleanup MMIO mapping, free memory
     */
    virtual void stop(IOService *provider) override;

    /*!
     * @brief Free
     */
    virtual void free() override;

    /*!
     * @brief Create IOUserClient bridge (IOServiceOpen handler)
     *
     * Called by IOKit when a user-space process calls IOServiceOpen().
     * Returns a new MyIntelGPUClient for selector-based GEM alloc/map.
     */
    virtual IOReturn newUserClient(task_t resettingTask, void *securityID, UInt32 type, OSDictionary *properties,
                                   IOUserClient **handler) override;

    /*
     * ─────────────────────────────────────
     *  Power Management Helpers
     * ─────────────────────────────────────
     */
    void disablePowerGating(void);

    /*!
     * @brief Gen12 (Xe-LP / RPL-U 0xA7AC) GT+RCS workarounds and MOCS table
     *
     * 1:1 port of the Linux i915 7.0 workarounds that apply to the ADL-P
     * device info (RPL-U is described by adl_p_info):
     *   - intel_mocs.c: GEN12_GLOBAL_MOCS(0x4000..) + GEN9_LNCFCMOCS(0xB020..)
     *     for gen12_mocs_table, plus BLIT_CCTL MOCS for the copy engine
     *   - intel_workarounds.c: gen12_gt_workarounds_init, gen12_ctx_workarounds_init
     *     and the ALD-P branches of rcs_engine_wa_init
     * Masked registers follow the bspec convention: upper 16 bits = mask.
     * MCR registers are steered through GEN8_MCR_SELECTOR (0xFDC, bit31).
     * Caller must be in a forcewake window (this helper takes its own).
     */
    void applyGen12Workarounds(void);

    /*!
     * @brief Host GT RPS init (i915 intel_rps_enable → gen9_rps_enable)
     *
     * Opt-in: runs only with myigpu_rps=1 (or -myigpu_rps); default is OFF so
     * firmware manages clocks. -myigpu_norps (or myigpu_norps=1) always wins.
     * When enabled, reads GEN6_RP_STATE_CAP / GEN10_FREQ_INFO_REC, validates
     * RP0/RP1/RPn, masks host PM interrupts, programs the hardware governor
     * EI/thresholds and GEN6_RP_CONTROL, then requests RP1 (efficient). No
     * GTPM handler is installed in this slice; the HW governor scales on its own.
     *
     * @return true = RPS programmed and enabled
     */
    bool rpsInitHardware(void);
    void rpsDisableHardware(void);
    void rpsNotifyEngineActivity(void);

    /*
     * ─────────────────────────────────────
     *  MMIO Register Access
     * ─────────────────────────────────────
     */

    /*!
     * @brief 32-bit register MMIO BAR0
     *
     * :
     * 1. translateAddress(offset) → fake offset real
     *    2. *reinterpret_cast<volatile uint32_t*>(fRegs + realOffset)
     *    3. OSSynchronizeIO() → memory barrier
     *
     * @param offset MMIO register offset ( Ice Lake)
     * @return register 32-bit
     */
    virtual uint32_t readReg32(uint32_t offset);

    /*!
     * @brief 32-bit register MMIO BAR0
     *
     * :
     *    1. translateAddress(offset) → real offset
     *    2. volatile store
     *    3. OSSynchronizeIO() → write buffer drain
     *
     * @param offset MMIO register offset ( Ice Lake)
     * @param value
     */
    virtual void writeReg32(uint32_t offset, uint32_t value);

    /*
     * ─────────────────────────────────────
     *  Aperture Access (BAR2 / GMADR)
     * ─────────────────────────────────────
     */

    /*!
     * @brief 32-bit Aperture (BAR2)
     *
     *  Aperture = CPU-mappable window to GGTT.
     * CPU access buffer objects GGTT.
     *
     * @param apertureOffset offset aperture window
     * @return 32-bit value
     */
    virtual uint32_t readAperture32(uint64_t apertureOffset);

    /*!
     * @brief 32-bit Aperture (BAR2) Write-Combined
     *
     * CPU → GPU data transfer (staging buffer, cursors, etc.)
     * flush WC buffer :
     * - IODelayWriteCombined(uint32_t)
     *    - OSSynchronizeIO() (heavy-weight)
     *
     * @param apertureOffset offset aperture window
     * @param value
     */
    virtual void writeAperture32(uint64_t apertureOffset, uint32_t value);

    /*
     * ─────────────────────────────────────
     *  GGTT / Cache Management
     * ─────────────────────────────────────
     */

    /*!
     * @brief  GGTT TLB Invalidate
     *
     * Register: GFX_FLSH_CNTL_GEN6 = 0x101008 (Gen6+)
     *
     * Linux i915 ggtt->invalidate() (gt/intel_ggtt.c:197-198):
     *   intel_uncore_write_fw(uncore, GFX_FLSH_CNTL_GEN6, GFX_FLSH_CNTL_EN);
     *   intel_uncore_read_fw(uncore, GFX_FLSH_CNTL_GEN6);
     * → write GFX_FLSH_CNTL_EN (bit0 = 1), then posting-read.
     *   (Writing 0 = no-op — EN bit must be set.)
     */
    virtual bool ggttInvalidate(void);
    bool ggttInvalidateBegin(void); /* acquire forcewake (retry 1x); pair with End */
    void ggttInvalidateEnd(void);   /* GT+VCS0+BCS0 TLB writes + done-poll + release */

    /*!
     * @brief Gen12 per-engine TLB invalidate (gt/intel_tlb.c
     *        mmio_invalidate_full): MCR-multicast writes to
     *        GEN12_GFX/VD/VE/BLT_TLB_INV_CR (0xCED8-0xCEE4) plus OA
     *        0xCEEC (Wa_2207587034, adl-p), VD/VE as masked-field enables,
     *        polls the done bits. Distinct from ggttInvalidate() (GGTT
     *        flush via GFX_FLSH_CNTL_GEN6). Called once after PPGTT setup
     *        at ring init — never on the per-submit hot path.
     */
    virtual void gtInvalidateTlbFull(void);

    /*! @brief Static trampoline for GGTTInvalidateFunc (invalidate-by-contract
     *  in gemBufferBindToGGTT/UnbindFromGGTT/Destroy). Casts context back to
     *  MyIntelGPU* and runs the full ggttInvalidate() protocol. */
    static bool ggttInvalidateTrampoline(void *context, int phase);

    /*!
     * @brief  GGTT Hardware Init (Gen8+)
     *
     * Reads GTT PTE storage size from SNB_GMCH_CTRL (PCI config 0x50),
     * computes the GTT Stolen Memory (GSM) base = BAR0 phys + 8MB,
     * maps the PTE array (UC on Gen12+), and fills fGsm/fGttTotal.
     *
     * Linux: gen8_gmch_probe() → gen8_get_total_gtt_size()
     *              → ggtt_probe_common()
     *
     * @return true = GGTT ready, false = continue framebuffer-only
     */
    virtual bool ggttInitHardware(void);

    /*!
     * @brief  Stolen DRAM detection — runs EARLY (Phase 2+, before GGTT).
     *
     * Reads the stolen DRAM base from GEN6_DSMBASE (MMIO 0x1080C0,
     * bits [63:20]) and the size from SNB_GMCH_CTRL GMS (PCI 0x50,
     * bits [15:8] × 32MB for GMS < 0x10).
     *
     * Needed BEFORE ggttInitHardware() because MyIntelFramebuffer is
     * created in Phase 5d while ggttInitHardware runs in Phase 6 —
     * the PTE-run scan there happens too late for createVRAMDescriptor().
     * (Observed: 2026-08-14 display mode boot → stub 0x40 aperture →
     * WindowServer SIGBUS in vRotate because WindowServer got 64 bytes.)
     *
     * Linux: i915_gem_stolen.c setup stolen → GEN6_DSMBASE & GEN11_BDSM_MASK
     *
     * @return true = fStolenBase/fStolenSize valid
     */
    virtual bool detectStolenMemory(void);

    /*!
     * @brief CPU Cache Line Flush — non-coherent platforms
     *
     * Linux drm_clflush_virt_range():
     * - CLFLUSH instruction x86_64
     * - flush cache line (aligned)
     * - compiler barrier (OSMemoryBarrier) /
     *
     * cache (WB) GPU
     * ( iGPU Gen9+ has_llc==1 ;
     * discrete Gen12+ DG2/MTL has_llc==0)
     *
     * @param addr virtual address flush
     * @param size (bytes)
     */
    virtual void clflushRange(const void *addr, size_t size);

    /*
     * ─────────────────────────────────────
     *  Display / Panel Initialization
     * ─────────────────────────────────────
     */

    virtual bool initDisplay(void);
    virtual bool enableDisplayPowerWells(void);
    virtual bool panelPowerOn(void);
    virtual bool initCDCLK(void);
    virtual bool initDPLL(void);
    virtual bool initDDI(void);
    virtual bool initBacklight(void);
    virtual bool setPanelBrightness(uint32_t brightnessPercent);
    virtual uint32_t getPanelBrightness(void);
    virtual void dumpDisplayStatus(void);

    /*!
     * @brief  Snapshot BIOS display pipeline state (plane 1A / pipe A /
     *         transcoder A) — Phase 4.3 evidence gathering.
     *
     * Taken AFTER ggttInitHardware but BEFORE WindowServer starts.
     * Hypothesis (2026-08-14, frozen logo): WindowServer picks our
     * MyIntelFramebuffer for the panel, releases NDRV, and NDRV turns
     * OFF plane 1A on release → panel freezes on the last frame (logo)
     * while the system keeps running. The delayed dump at t+10s tells
     * us whether the plane lost ENABLE after WindowServer takeover.
     */
    virtual void snapshotDisplayState(void);

    /*!
     * @brief  Delayed re-dump of the display pipeline (t+10s) + verdict.
     * Run from an IOTimerEventSource on the workloop (t+10s) so we can
     * observe what WindowServer did to the hardware without blocking
     * start() and without a raw kernel thread (2.0.208 thread variant
     * hard-hung the boot ~3.5s in — regression vs 2.0.207).
     */
    virtual void dumpDelayedDisplayState(void);
    virtual void armDelayedDisplayDump(void);
    virtual void delayedDumpTimerFired(IOTimerEventSource *sender);
    static IOReturn sDelayedDumpArmAction(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3);
    static void sDelayedDumpTimerFired(OSObject *owner, IOTimerEventSource *sender);

    /* Step A (vblank feed): synthetic 60Hz vblank ticker — drives
     * MyIntelFramebuffer::handleVblank() via notifyVblank() so the
     * frame counter runs (>0) without depending on the HW display
     * interrupt that never fires on this Gen12 RPL path. Armed at the
     * end of the deferred FB start, recurring every 16 ms. */
    virtual void armVblankTicker(void);
    virtual void vblankTimerFired(IOTimerEventSource *sender);
    static void sVblankTimerFired(OSObject *owner, IOTimerEventSource *sender);

    /* Phase 5d hang fix (2.0.212) — deferred framebuffer start.
     * start()/registerService()/safeInitInterrupts() run on the workloop
     * thread ~1s AFTER MyIntelGPU::start() returns (Phase 7 registerService
     * done), so the synchronous IOKit calls no longer block the serialized
     * matching / display-wrangler thread — the deterministic boot hang with
     * display mode (ALIVE ticker proved the workloop stayed alive while IOKit
     * was stuck). new/init/attachToParent stay synchronous in Phase 5d. */
    virtual void armDeferredFramebufferStart(void);
    virtual void framebufferStartTimerFired(IOTimerEventSource *sender);
    static IOReturn sFramebufferStartArmAction(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3);
    static void sFramebufferStartTimerFired(OSObject *owner, IOTimerEventSource *sender);

    /* Program Pipe A plane 1 to scan out a GEM buffer (framebuffer test).
     * If fillTestPattern=true (default), writes a test pattern (luma/UV) before scanout.
     * If fillTestPattern=false, SKIPS the fill — assumes buffer already contains valid
     * NV12 pixels (e.g. from VDBOX decode). Only clflush + register writes are done.
     * hActive/vActive default to 1920/1080 for backward compatibility.
     * Returns true if PLANE_SURFLIVE latched buf->ggttOffset. */
    virtual bool programPlane(MyIntelGEMBuffer *buf, bool fillTestPattern = true, uint32_t hActive = 1920,
                              uint32_t vActive = 1080);

    /* Restore the plane state that programPlane() overwrote, using the
     * snapshot stored in the buffer. Call before destroying a buffer that
     * was bound to a plane — otherwise the plane scans freed GGTT and the
     * panel goes black. */
    virtual void restorePlane(MyIntelGEMBuffer *buf);

    /*
     * ─────────────────────────────────────
     *  FakeID Helpers
     * ─────────────────────────────────────
     */

    /*!
     * @brief PCI Device ID
     *
     * Flow ( intel_device_info_runtime_init_early()):
     * 1. PCI config space → device ID
     * 2. (ADL-S/P, TGL, ICL, RPL)
     * 3. ADL/TGL/RPL → fFakeGen = 12 (native Gen12 MMIO)
     * 4. ICL → fFakeGen = 11 (native Gen11 MMIO)
     * 5. → fFakeGen = 0 (English mode)
     *
     * GMD_ID register (0xD8C)
     * IP version
     *
     * @return (device ID + revision) 0
     */
    virtual uint32_t detectHardwareGeneration(void);

    /*!
     * @brief Translation Entry Dynamic Offset
     *
     * :
     * - entry engine offset
     * - entry cursor register
     * - fakeBase
     *
     * start() detectHardwareGeneration()
     */
    virtual void buildTranslationTable(void);

    /*!
     * @brief MMIO offset Translation
     *
     * offset macOS (Ice Lake expected)
     * offset Alder Lake
     *
     * 3 :
     * 1. offset fakeBase entry
     * 2. → return realBase + (offset - fakeBase)
     * 3. → return offset (pass-through)
     *
     * @param fakeOffset offset Ice Lake
     * @return offset
     */
    virtual uint32_t translateAddress(uint32_t fakeOffset);

    /* Public Accessors child classes (IntelFramebuffer ) */
    IOMemoryMap *getMMIOMap(void) const { return fMMIOMap; }
    IOMemoryMap *getApertureMap(void) const { return fApertureMap; }
    volatile uint8_t *getRegs(void) const { return fRegs; }
    IOPCIDevice *getPCIDevice(void) const { return fPCIDevice; }

    /* BAR2 (GMADR) Physical descriptor — returned to the framebuffer via getVRAMRange() */
    IODeviceMemory *getApertureDeviceMemory(void) const { return static_cast<IODeviceMemory *>(fApertureDesc); }

    /**
     * fRegs kernel virtual address space
     * ( VMware virtual GPU BAR0 map 0x2000)
     */
    bool isValidRegs(void) const {
        uint64_t va = reinterpret_cast<uint64_t>(fRegs);
        return (va >= kMinKernelVA && va <= kMaxKernelVA);
    }

    /*
     * ─────────────────────────────────────
     *  Safe Lazy Interrupt Init
     * ─────────────────────────────────────
     */

    /*!
     * @brief Interrupt ( start() )
     *
     * 2000 microseconds initInterrupts()
     * Hardware Register Kernel
     *
     * Kernel Hang Interrupt Controller
     * start()
     *
     * @return true = success
     */
    bool safeInitInterrupts(void);

    /*!
     * @brief Property Changes ( Lazy Trigger)
     *
     * IOFramebuffer User Space Property
     * → safeInitInterrupts()
     *
     * @param properties Dictionary properties
     * @return kIOReturnSuccess error
     */
    virtual IOReturn setProperties(OSObject *properties) override;

    /*!
     * @brief  Vblank Event Notification
     *
     * IntelFramebuffer::handleInterrupt()
     * Vblank interrupt MyIntelFramebuffer::handleVblank()
     * → VSync event user space
     */
    void notifyVblank(void);

    /*
     * ─────────────────────────────────────
     *  Gen11/12 Distributed Interrupt Path
     * ─────────────────────────────────────
     *
     *  Mirrors i915 gt/intel_gt_irq.c (gen11_irq_handler →
     *  gen11_gt_irq_handler → gen11_gt_engine_identity):
     *   - IOInterruptEventSource owns PCI interrupt index 0 (GPU-only
     *     mode; IntelFramebuffer registers its own source only when the
     *     display path is enabled).
     *   - sInterruptHandler reads GEN11_GFX_MSTR_IRQ (0x190010):
     *       DISPLAY bit 16 → legacy vblank path
     *       GT_DW_IRQ(0/1)  → engine bank scan (identity decode)
     *   - Enable chain (postinstall order): RCS0/BCS_RSVD_INTR_MASK =
     *     ~smask (0x190090/0x1900a0), RENDER_COPY_INTR_ENABLE = dmask
     *     (0x190030), then GFX_MSTR_IRQ = GEN11_MASTER_IRQ (0x190010).
     *   - HW enable is compiled on; the polling path remains as fallback.
     */

    /*! @brief Workloop for the engine interrupt event source (lazy) */
    IOWorkLoop *getWorkLoop(void);

    /*!
     * @brief Arm the Gen11 GT engine interrupt path (GPU-only mode)
     *
     * Creates IOInterruptEventSource on PCI vector index 0 (fallback 1),
     * then runs the gen11_gt_irq_postinstall enable chain.  The polling
     * path remains as fallback.
     */
    void armEngineInterrupts(void);

    /*!
     * @brief Emit ring command set 2 (flush + NOOP + USER_INTERRUPT)
     *
     * Runs after the set-1 completion interrupt (RCS0 USER bit).  Appends
     * to the ring at the current tail (set 1 left head==tail==24) and
     * re-submits through the execlists LRC path.
     */
    void kickCommandSet2(void);

    /*!
     * @brief Queue client work through the RCS ring (execlists path)
     *
     * Public entry for MyIntelGPUClient (IOUserClient selector 3).
     * Mirrors the armEngineInterrupts() seed: raises the ring's
     * workPending gate under fEngineLock, then kicks command set 2
     * (flush + NOOP + USER_INTERRUPT → ELSP submit).  Thread-safe
     * against the IRQ workloop (IOInterruptEventSource handler runs in
     * thread context, so a mutex — IOLock — is safe on both sides).
     *
     * @return kIOReturnSuccess  work queued (or already consumed by a
     *         racing IRQ kick — the one-shot gate makes both equal)
     * @return kIOReturnNotReady accel/ring not initialized
     */
    kern_return_t submitClientTaskViaRing(uint32_t taskType, uint64_t packetData);

    /*!
     * @brief Milestone A: queue an RCS empty batch whose only store writes
     *        @p magic to a dedicated 4 KB fence page, then poll for it.
     *
     * The fence page is allocated lazily, mapped into the RCS PPGTT and
     * cleared before submission.  A timeout is not an I/O error: the caller
     * receives the last observed value so the userspace probe can
     * distinguish "submitted but no fence" from "submit failed".
     *
     * @return kIOReturnSuccess when the batch was queued and polled
     * @return kIOReturnBadArgument when observed is NULL
     * @return kIOReturnNotReady when RCS/accel is not ready
     * @return kIOReturnNoMemory / kIOReturnError on fence setup or submit failure
     */
    kern_return_t submitRcsFenceStore(uint32_t magic, uint32_t timeoutMs, uint32_t *observed);

    /*!
     * @brief Milestone B: render a real RGBA surface on RCS, flush it, fence
     *        it, and optionally copy it with the BCS engine.
     *
     * @param params Pattern, colors, fence magic, timeout, optional BCS copy.
     * @param result Fence observation, byte counts, checksums, result flags.
     * @return kIOReturnSuccess when the batch was submitted and polled;
     *         a fence timeout is reported through result->fenceObserved.
     */
    kern_return_t submitRcsFill(const MyIntelMilestoneBParams &params, MyIntelMilestoneBResult *result);

    /*!
     * @brief Create a userspace mapping descriptor for the Milestone B
     *        persistent surface (0x201) or copy buffer (0x202).
     */
    IOMemoryDescriptor *createMilestoneBDescriptor(uint32_t memoryType);

    /*!
     * @brief Legacy API — redirects to internal implementation (F8 compatibility)
     * @param batchBuffer Client GEM buffer (fence target / raw batch source)
     * @param taskType   Task type
     * @param packetData Opaque data (raw batch: byte offset inside batchBuffer)
     * @param aux        Extra client GEMs the raw batch dereferences (selector 29)
     * @param auxCount   Number of entries in @p aux
     * @return kIOReturnSuccess on success, error code on failure
     *
     * For kMyIntelTaskTypeRawBatch the kernel builds NO commands: it binds
     * @p batchBuffer (at the packetData offset) and every buffer in @p aux into
     * the RCS0 PPGTT and queues one MI_ARB_CHECK + BB_START|PPGTT|non-secure
     * jump into the caller's stream, retiring through the usual HWSP seqno +
     * USER_INTERRUPT. The stream must end with MI_BATCH_BUFFER_END.
     */
    kern_return_t submitClientTaskViaRing(void *batchBuffer, uint32_t taskType, uint64_t packetData,
                                          MyIntelGEMBuffer **aux = NULL, uint32_t auxCount = 0);

    /*!
     * @brief Queue an arbitrary rectangular 32bpp BCS blit from a client GEM
     *        to another client GEM. Both buffers are mapped into the BCS PPGTT
     *        window before the batch is queued, so the identity GGTT addresses
     *        in the command stream resolve.
     * @param pitch Bytes per row (0 = width * 4). Must be >= width * 4.
     * @return kIOReturnSuccess when the batch is queued to fRingBCS
     */
    kern_return_t submitBcsRectCopy(MyIntelGEMBuffer *src, MyIntelGEMBuffer *dst, uint32_t srcX, uint32_t srcY,
                                    uint32_t dstX, uint32_t dstY, uint32_t width, uint32_t height, uint32_t pitch,
                                    uint32_t *outSlot = NULL, uint32_t *outSeqno = NULL,
                                    bool waitForCompletion = false, uint32_t srcPitch = 0);

    /*!
     * @brief  Queue an XY_COLOR_BLT solid fill to the BCS ring: @c length bytes
     *         starting at @c offset in @c dst are written with @c color by the
     *         blitter (no CPU writes to the surface).
     * @param dst    Client GEM buffer to fill (mapped into the BCS PPGTT window)
     * @param offset Byte offset into @c dst (4-byte aligned)
     * @param length Bytes to fill (4-byte aligned, <= 1 MiB per call)
     * @param color  32-bit fill value written to every dword
     * @return kIOReturnSuccess when the batch is queued to fRingBCS
     */
    kern_return_t submitBcsColorFill(MyIntelGEMBuffer *dst, uint32_t offset, uint32_t length, uint32_t color,
                                     uint32_t *outSlot = NULL, uint32_t *outSeqno = NULL,
                                     bool waitForCompletion = false);

    /*!
     * @brief Cleanup completed in-flight batches by checking HWSP breadcrumb
     * @param ring Ring to check for completed seqnos
     */
    void cleanupInFlightBatches(MyIntelRing *ring);

    /*!
     * @brief Entry point for GT engine interrupt dispatch
     *
     * Called from the IOInterruptEventSource handler after the identity
     * decode (RCS0 = class 0, instance 0).  gt_dw0 is the raw
     * GEN11_GT_INTR_DW(0) snapshot; RCS0 USER bit (bit 0) → kick set 2.
     */
    void processEngineInterrupt(uint32_t gt_dw0);

    /*! @brief Drain Gen11+ CSB entries + retire completed HWSP seqnos.
     *  @param csbWritePtr write pointer from the CSB identity payload
     *         (0 = read HWS_CSB_WRITE_DWORD from the HWSP page). */
    void processCsbAndFences(uint32_t csbWritePtr);

    /*! @brief Primary-context filter: ack/disable GT master, defer work to
     *  the secondary handler.  Returns true only for a GT/display IRQ. */
    static bool sInterruptFilter(OSObject *owner, IOFilterInterruptEventSource *sender);

    /*! @brief Static IOKit interrupt trampoline (IOInterruptEventSource) */
    static void sInterruptHandler(OSObject *target, IOInterruptEventSource *sender, int count);

    /*
     * ─────────────────────────────────────
     *  Phase 6 — Power Management
     * ─────────────────────────────────────
     */

    virtual bool forceWakeGet(void);
    virtual void forceWakePut(void);
    void mediaForceWakeGet(void);
    void mediaForceWakePut(void);
    bool mediaForceWakeAssert(uint32_t vdboxInstance, bool vebox, uint32_t timeoutUs);
    virtual bool rc6Enable(void);
    virtual void rc6Disable(void);
    virtual bool gpuSuspend(void);
    virtual bool gpuResume(void);
    virtual void dumpPMStatus(void);

    /*!
     * @brief  Initialize GPU hardware acceleration engines
     *
     *  Create RCS + BCS ring buffers, set up GGTT page tables
     *  and emit initial ring commands.
     *
     *  Called from start() after Phase 6 (GGTT invalidate).
     *
     * @return true = success (non-fatal if false — kext still loads)
     */
    virtual bool initHardwareAcceleration(void);

    /*!
     * @brief  Full GT engine reset before execlist init (i915 gt_sanitize path)
     *
     *  Mirrors i915 gen8_reset_engines: per-engine RING_RESET_CTL handshake
     *  (assert REQUEST, wait READY_TO_RESET) then GDRST = GRDOM_FULL write
     *  and poll-until-zero, then deassert REQUEST.  Called from
     *  initHardwareAcceleration() before ringCreate so HW starts in a
     *  known-reset state (HW rejects execlist contexts otherwise).
     *
     * @return true = reset acked, false = timeout (non-fatal — caller continues)
     */
    bool gtResetEngines(void);

    /*
     * ─────────────────────────────────────
     *  GEM/Ring Callback Trampolines (static)
     * ─────────────────────────────────────
     *
     *  These bridge the C-style function pointers in MyIntelRingCallbacks
     *  to MyIntelGPU instance methods.
     */

    /* MMIO read trampoline */
    static uint32_t _readReg32(void *context, uint32_t offset);
    /* MMIO write trampoline */
    static void _writeReg32(void *context, uint32_t offset, uint32_t value);
    /* GEM alloc trampoline — allocates a GEM buffer in GGTT */
    static void *_gemAlloc(void *context, uint32_t size, uint32_t flags);
    /* GEM free trampoline */
    static void _gemFree(void *context, void *buffer);
    /* Get GGTT offset of gem buffer */
    static uint32_t _gemGetOffset(void *context, const void *buffer);
    /* Get CPU vaddr of gem buffer */
    static void *_gemGetVAddr(void *context, const void *buffer);
    static const uint64_t *_gemGetPagesPhys(void *context, const void *buffer);
    /* Force-wake acquire trampoline */
    static bool _forceWakeGet(void *context);
    /* Force-wake release trampoline */
    static void _forceWakePut(void *context);
    /* IRQ-path query trampoline (2.0.229) */
    static bool _inIrqContext(void *context);
    static void _clflush(void *context, const void *addr, uintptr_t size);

    MyIntelRing *getRingRCS(void) const { return fRingRCS; }
    /* vdbox_sfc_access mask (physical instance bits) for ADS genericInfo[1].
     * Textbook (intel_engine_cs.c:782-796) only sets BIT(i) for engines that
     * are enumerated AND fused on — hasSfc alone (computed for every slot)
     * must not claim SFC access for a non-enumerated engine. */
    uint32_t getVdboxSfcAccessMask(void) const {
        static const uint32_t physOfSlot[4] = {0, 2, 1, 3};
        uint32_t mask = 0;
        for (int i = 0; i < 4; i++)
            if (fVdboxInstances[i].enumerated && fVdboxInstances[i].hasSfc)
                mask |= (1U << physOfSlot[i]);
        return mask;
    }
    /* VDBOX_MASK(gt) equivalent for ADS engine_enabled_masks[VIDEO]:
     * physical-instance bits of enumerated VDBOXes (intel_engine.h:98
     * ENGINE_INSTANCES_MASK normalization; VCS0+VCS2 -> 0b101 = 5). */
    uint32_t getVdboxEnabledMask(void) const {
        static const uint32_t physOfSlot[4] = {0, 2, 1, 3};
        uint32_t mask = 0;
        for (int i = 0; i < 4; i++)
            if (fVdboxInstances[i].enumerated)
                mask |= (1U << physOfSlot[i]);
        return mask;
    }
    /* Slot = our media-table index (0=phys0/VCS0, 1=phys2/VCS2, 2=phys1, 3=phys3) */
    bool isVdboxEnumerated(int slot) const {
        if (slot < 0 || slot >= 4)
            return false;
        return fVdboxInstances[slot].enumerated;
    }
    MyIntelRing *getRingBCS(void) const { return fRingBCS; }
    MyIntelRing *getVCSRing(void) const { return fRingVCS; }
    MyIntelRing *getVCS2Ring(void) const { return fRingVCS2; }
    /* 2.0.255: drop all queued-but-dead batches after an engine reset
     * (takes fEngineLock internally; call with no lock held). */
    void vcsFlushPendingQueue(void);
    MyIntelRingCallbacks *getRingCallbacks(void) const { return fRingCallbacks; }
    volatile uint8_t *getApertureVA(void) const { return fApertureVA; }

    /* Phase 9 — GEM user-space accessors (VCS client buffer allocation, kext side) */
    uint32_t *getGsm(void) const { return (uint32_t *)fGsm; }
    uint64_t getApertureSize(void) const { return fApertureSize; }
    uint32_t getGttTotal(void) const { return fGttTotal; }

    /* PerformanceStatistics (Stats.app / Activity Monitor GPU). */
    virtual OSObject *copyProperty(const OSSymbol *aKey) const APPLE_KEXT_OVERRIDE;
    virtual bool serializeProperties(OSSerialize *s) const APPLE_KEXT_OVERRIDE;
    IOLock *getGucMmioLock(void) const { return fGucMmioLock; }

  private:
    /*! @brief kickCommandSet2 body — MUST be called with fEngineLock held.
     *         Public wrapper acquires the lock, then calls this. Kicks the
     *         given ring (RCS or BCS per taskType); the RCS path is
     *         unchanged from before (fRingRCS). */
    void kickRingLocked(MyIntelRing *ring);

    /*
     * ─────────────────────────────────────
     *  Member Variables
     * ─────────────────────────────────────
     */

    /* PCI Device */
    IOPCIDevice *fPCIDevice; /*!< IOPCIDevice (provider) */

    /* MMIO (BAR0) */
    IOMemoryMap *fMMIOMap;   /*!< IOMemoryMap BAR0 (64-bit prefetchable) */
    volatile uint8_t *fRegs; /*!< Virtual address MMIO registers */

    /* Aperture (BAR2 / GMADR) */
    IOMemoryMap *fApertureMap;     /*!< IOMemoryMap BAR2 (aperture/GMADR) */
    volatile uint8_t *fApertureVA; /*!< Virtual address aperture window */
    uint64_t fApertureSize;        /*!< aperture ( 256MB) */

    /* Hardware Info */
    uint32_t fDeviceID;          /*!< PCI Device ID () */
    uint32_t fRevision;          /*!< PCI Revision ID */
    uint32_t currentAddressMode; /*!< I/OVA address mode from Development personality (64 = 64-bit) */
    uint32_t fGraphicsVer;       /*!< Graphics IP version (GRAPHICS_VER)
= 12 ADL/TGL/RPL, 11 ICL */
    uint8_t fFakeGen;            /*!< Fake Generation ID:
11 = Ice Lake
12 = Alder Lake
0 = , pass-through */
    bool fUseGmdId;              /*!< true GMD_ID register
                                                                    (Meteor Lake+) */

    /* GGTT Info */
    uint32_t fGttTotal;           /*!< GGTT total entries (pages) */
    uint32_t fMappableEnd;        /*!< mappable aperture */
    volatile uint32_t *fGsm;      /*!< GTT Stolen Memory (page table array) */
    IOMemoryDescriptor *fGSMDesc; /*!< GSM (GTT PTE array) descriptor */
    IOMemoryMap *fGSMMap;         /*!< GSM (GTT PTE array) UC mapping */
    void *fScratchBuf;            /*!< GGTT scratch page buffer (cleared PTEs point here) */
    uint64_t fScratchPte;         /*!< scratch PTE encode: phys|PRESENT */

    /* HuC Firmware Load — set by client before VCS init */
    uint32_t fwGgttOffset;      /*!< Firmware GGTT offset (set by client via GEM buffer) */
    uint32_t fwSize;            /*!< Firmware binary size in bytes */
    bool fHuCLoaded;            /*!< True if HuC firmware authenticated */
    bool fHuCDmad;              /*!< True if HuC image DMA'd into WOPCM */
    bool fWOPCMReady;           /*!< True if WOPCM partition was programmed */
    MyIntelGEMBuffer *fCtbBlob; /*!< CTB blob (GuC command transport), allocated once */
    MyIntelGEMBuffer *fGucAdsBlob; /*!< GuC Additional Data Structure, allocated once */
    uint32_t gucGgttOffset;     /*!< GuC firmware GGTT offset (set by client) */
    uint32_t gucSize;           /*!< GuC firmware binary size in bytes */
    bool fGuCLoaded;            /*!< True if GuC firmware has been loaded */

    /* Phase 4.2 — Stolen Memory (VRAM) Info */
    uint64_t fStolenBase; /*!< Physical base of stolen DRAM (from GGTT PTE[0]) */
    uint32_t fStolenSize; /*!< Stolen DRAM size in bytes (fbEnd * 4096) */

    /* Phase 4.4 — VRAM Pool (GTT-addressed) Info */
    uint64_t fVramPoolSize; /*!< VRAM pool bytes = min(3072MB, fGttTotal*4096) */

    /* Phase 4.3 — display pipeline snapshot (BIOS baseline, display mode) */
    uint32_t fSavedPlaneCtl;                    /*!< PLANE_CTL_1A at snapshot */
    uint32_t fSavedPlaneStride;                 /*!< PLANE_STRIDE_1A at snapshot */
    uint32_t fSavedPlaneSize;                   /*!< PLANE_SIZE_1A at snapshot */
    uint32_t fSavedPlaneSurf;                   /*!< PLANE_SURF_1A at snapshot (GGTT page) */
    uint32_t fSavedPipeConf;                    /*!< PIPE_CONF_A at snapshot */
    uint32_t fSavedTransConf;                   /*!< TRANS_CONF_A at snapshot */
    bool fPlaneSnapshotValid;                   /*!< true after snapshotDisplayState() */
    IOTimerEventSource *fDelayedDumpTimer;      /*!< t+10s dump + alive ticks (recurring) */
    IOTimerEventSource *fFramebufferStartTimer; /*!< deferred FB start (t+30s, workloop; see MyIntelGPU.cpp:3270-3276) */
    IOTimerEventSource *fVblankTimer;           /*!< Step A: synthetic 60Hz vblank ticker */
    uint32_t fVblankTick;                       /*!< Step A: tick count (diag) */
    IOTimerEventSource *fEdidTimer; /*!< EDID passthrough retry loop: first fire t+1s, re-arm every 2s up to 45 tries */
    static const uint32_t kEdidMaxRetries = 90; /*!< max EDID injection attempts (0.5s interval => 45s window) */
    uint32_t fEdidRetries;                      /*!< EDID retry counter (reset on arm, capped at kEdidMaxRetries) */
    bool fEdidDebug;                            /*!< EDID diagnostic logging (disabled) */
    bool fEdidLegacyDone;                       /*!< legacy AppleDisplay EDID injected; suppress redundant scans/logs */
    IONotifier *fEdidNotifier;                  /*!< AppleDisplay first-publish match (kills the race) */
    bool injectEDIDOnce(void);
    static bool sEdidPublished(void *target, void *refCon, IOService *newService, IONotifier *notifier);
    static void sEdidTimerFired(OSObject *owner, IOTimerEventSource *sender);
    void armEDIDPassthrough(void);
    /* Phase 4c-1 plane scanout self-test (disabled) */
    IOTimerEventSource *fPlaneTimer; /*!< one-shot t+15s plane flip */
    MyIntelGEMBuffer *fPlaneTestBuf; /*!< bound test buffer (restored+freed in stop) */
    static void sPlaneTimerFired(OSObject *owner, IOTimerEventSource *sender);
    void armPlaneSelfTest(void);
    bool fPlaneNV12; /*!< programPlaneNV12 path */
    /* Phase 4c-2 double-buffer flip test (disabled) */
    IOTimerEventSource *fFlipTimer;          /*!< recurring 500ms A<->B flips */
    MyIntelGEMBuffer *fFlipBufs[2];          /*!< double-buffer pair (both restored+freed in stop) */
    uint32_t fFlipIdx;                       /*!< which buffer is on screen */
    uint32_t fFlipCount;                     /*!< flips done (auto-stop at 60) */
    bool flipPlaneTo(MyIntelGEMBuffer *buf); /*!< no-snapshot SURF flip + latch poll */
    static void sFlipTimerFired(OSObject *owner, IOTimerEventSource *sender);
    void armFlipTest(void);
    /* Phase 4d-α mirror takeover: IONDRV fb -> our GEM scanout */
    IOTimerEventSource *fBridgeTimer; /*!< recurring 100ms mirror refresh */
    MyIntelGEMBuffer *fBridgeBuf;     /*!< mirror buffer A */
    MyIntelGEMBuffer *fBridgeBufB;    /*!< mirror buffer B (double-buffer) */
    bool fBridgeShownA;               /*!< true when A is the scanned-out one */
    uint32_t fBridgeStall;            /*!< consecutive emits w/o head advance */
    bool fBridgeExeclistsOff;         /*!< circuit breaker latched */
    uint32_t fBridgeTicks;            /*!< mirror copies done */
    const char *fBridgeWhy;           /*!< last blit-skip reason (diag) */
    static void sBridgeTimerFired(OSObject *owner, IOTimerEventSource *sender);
    void armBridgeMirror(void);
  public:
    MyIntelGEMBuffer *getBridgeBuf(void) const { return fBridgeBuf; }
    uint64_t getStolenBase(void) const { return fStolenBase; }
    uint32_t getStolenSize(void) const { return fStolenSize; }
    uint64_t getVramPoolSize(void) const { return fVramPoolSize; }
    /* BCS0 telemetry accessors (defined in MyIntelGPU.cpp: MyIntelRing is only
     * forward-declared here). */
    uint64_t getBcsSubmitted(void) const;
    uint64_t getBcsCompleted(void) const;
    uint32_t getBcsLiteRestores(void) const;
    uint32_t getBcsDropped(void) const;
    uint32_t getBcsPending(void) const;
    uint64_t getBcsRingDrained(void) const;
    bool isBcsRingInitialized(void) const;
    void refreshBcsTelemetry(void);
    void bcsCompletionIrq(void); /*!< non-blocking BCS retire/kick from IRQ */
    virtual bool ensureAccelBridgeBuffer(void);
  private:
    /* Phase B: deferred accelerator adoption — node appears AFTER WindowServer
     * is stable so SW compositor never sees a half-built GPU path at boot */
    IOTimerEventSource *fAccelDeferTimer; /*!< one-shot t+45s node create */
    uint32_t fAccelDeferMode;             /*!< attach mode (1=this, 2=PCI) */
    static void sAccelDeferTimerFired(OSObject *owner, IOTimerEventSource *sender);
    void armAccelDefer(uint32_t mode);
#if !MYINTEL_THIN_BRIDGE
    bool createAcceleratorNode(uint32_t mode);
#endif
    /* Phase B step-machine: freeze-safe incremental adoption via ioctls */
#if !MYINTEL_THIN_BRIDGE
    class MyIntelAccelerator *fAccelStepObj; /*!< alloc'd, not attached */
#endif
    uint32_t fAccelStepMode;                 /*!< remembered attach mode */
    bool accelStepAlloc(uint32_t mode);
    bool accelStepAttach(uint32_t parentSel); /*!< 0=this,1=PCI,2=IOResources */
    bool accelStepStart(void);
    /* Hypothesis #10: BCS blit as BATCH+BB_START (proven VDBOX/gem_test pattern) */
    MyIntelGEMBuffer *fAccelBatchBuf;    /*!< blit batch buffer (lazy alloc) */
    MyIntelGEMBuffer *fAccelBatchSrcBuf; /*!< blit source buffer with test pattern (lazy alloc) */
    bool accelBatchBlit(void);

    /*!
     * @brief Reusable batch-buffer pool for selector-25 (BCS rect copy).
     *
     * A per-submit gemBufferCreate() dominated the ioctl cost (~7 ms, mainly
     * the GGTT invalidate trampoline). Buffers are allocated lazily, mapped
     * into the BCS PPGTT once, and recycled only after the GPU has retired
     * the submission that used them: each batch ends with an
     * MI_STORE_DWORD_IMM_GEN4 breadcrumb into fBcsFenceBuf[idx], and a slot is
     * free once that dword equals the seqno recorded at submit time.
     */
    static const uint32_t kMyIntelBcsPoolSize = 8;
    MyIntelGEMBuffer *fBcsBatchPool[kMyIntelBcsPoolSize];
    uint32_t fBcsBatchPoolCount;                 /*!< buffers created so far */
    MyIntelGEMBuffer *fBcsFenceBuf;              /*!< 4 KB PPGTT fence page, one dword per slot */
    MyIntelGEMBuffer *fRcsFenceBuf;              /*!< 4 KB RCS PPGTT fence page (Milestone A) */
    MyIntelGEMBuffer *fMilestoneBSurface;        /*!< 64 KB RCS render target */
    MyIntelGEMBuffer *fMilestoneBCopy;           /*!< 64 KB BCS copy target */
    MyIntelGEMBuffer *fMilestoneBBatch;          /*!< persistent 256 KB RCS batch */
    uint32_t fMilestoneBLastSeqno;               /*!< batch seqno awaiting HWSP retire */
    volatile uint32_t fMilestoneBBusy;           /*!< serializes Milestone B calls */
    uint32_t fBcsSlotSeqno[kMyIntelBcsPoolSize]; /*!< seqno the GPU must reach */
    uint32_t fBcsSlotPostfix[kMyIntelBcsPoolSize]; /*!< ring tail when that batch's BB_START was emitted */
    uint32_t fBcsSeqno;                          /*!< monotonic submit counter (never 0) */
    uint64_t fBcsFenceCompleted;                  /*!< fence-verified BCS batches retired */
    uint64_t fBcsPubSubmitted;                   /*!< last published BCS0Submitted */
    uint64_t fBcsPubCompleted;                   /*!< last published BCS0Completed */
    bool fBcsPubValid;                           /*!< publish cache valid */

    /* PerformanceStatistics delta snapshot (Stats.app). */
    OSDictionary *makePerformanceStatistics(void) const;
    mutable uint64_t fPerfLastDev;
    mutable uint64_t fPerfLastRen;
    mutable uint64_t fPerfLastBlit;
    mutable uint64_t fPerfLastTime;
    mutable bool     fPerfInit;
    /* Lock-free cached utilization snapshot (5.0.464): property reads from
     * ioreg/Stats.app and MyIntelAccelMTL may arrive concurrently; a shared
     * time-windowed snapshot prevents double-consuming the submit deltas. */
    mutable uint32_t fPerfUtilDev;
    mutable uint32_t fPerfUtilRen;
    mutable uint32_t fPerfUtilBlit;
    mutable uint64_t fPerfBusyUntilNs;
    void retireBcsSlotsLocked(void);             /*!< count fence-completed pool slots */
    void dumpBcsEngineStateLocked(void);         /*!< one-shot HW state dump when the pool wedges */
    bool fBcsStateDumped;                        /*!< dump emitted once per boot */
    uint32_t fBcsNudgeHead;                     /*!< head at the last idle-engine nudge */
    uint32_t fBcsNudgeStrikes;                   /*!< re-posts at that head position */
    void publishBcsTelemetry(void);              /*!< BCS0* keys on the MyIntelGPU node */
    MyIntelGEMBuffer *acquireBcsBatchBufferLocked(uint32_t *slotOut, uint32_t *seqnoOut);
    bool bcsFenceEnsureLocked(void);
    kern_return_t rcsFenceEnsureLocked(void);
    kern_return_t milestoneBEnsureLocked(void);
    bool bcsSlotCompleteLocked(uint32_t idx);
    void bcsReleaseSlotLocked(uint32_t idx);
    bool accelBCSReset(void); /*!< Hyp#11: GDRST BCS + full reprogram */
    /* BCS engine-reset handshake — i915 gen8_engine_reset_prepare/_cancel */
    IOReturn applyEngineResetWARC6Exit(IOPCIDevice *provider);
    void cancelBCSEngineReset(void);
    /* S1-S5 ownership drain: wait until the BCS owns nothing (pending empty,
     * all pool slots retired, LRC head==tail, execlist idle). Caller must NOT
     * hold the engine lock. kIOReturnTimeout = fail closed (slot quarantined). */
    IOReturn drainBcsOwnership(void);
    bool ppgttUnmapBatch(uint32_t ggttOffset, uint32_t pageCount); /*!< S4: PPGTT clear + TLB invalidate */
    void bcsWatchdogReset(const char *reason);                     /*!< S5: forensics + GDRST + fence poison */
    bool fBcsNeedsReset; /*!< set when a submit hung; the next submit sanitizes */
    uint32_t fAliveTick; /*!< alive-ticker count (5s per tick) */

    /* 2.0.223 display mode evidence harness — IRQ storm + counters */
    uint64_t fIrqTotal;   /*!< master IRQs serviced */
    uint64_t fIrqGt0;     /*!< GT_DW_IRQ(0) bank seen */
    uint64_t fIrqGt1;     /*!< GT_DW_IRQ(1) bank seen */
    uint64_t fIrqDisplay; /*!< GEN11_DISPLAY_IRQ seen */
    uint32_t fStormTick;  /*!< ALIVE tick of storm window */
    uint32_t fStormCount; /*!< IRQs in current tick window */
    volatile uint32_t fMediaUserIrqCount; /*!< media (VCS) USER_INTERRUPT IRQs, monotonic */

    /* Translation Table */
    RegisterTranslationEntry fTransTable[10]; /*!< register offset */
    int fTransCount;                          /*!< entry */

    /* Memory Map References — release stop() */
    IOMemoryDescriptor *fMMIODesc;     /*!< BAR0 IOMemoryDescriptor */
    IOMemoryDescriptor *fApertureDesc; /*!< BAR2 IOMemoryDescriptor */

    /* Framebuffer / Interrupt Manager */
#if !MYINTEL_THIN_BRIDGE
    class IntelFramebuffer *fFramebuffer;          /*!< Phase 3: Interrupt handler */
    class MyIntelFramebuffer *fDisplayFramebuffer; /*!< Phase 4: IOFramebuffer binding */
    class MyIntelAccelerator *fAccelerator;        /*!< Phase 6c: IOAccelerator binding */
#endif

    /* Gen11/12 engine interrupt plumbing (GPU-only mode owns index 0) */
    IOInterruptEventSource *fInterruptEventSource; /*!< PCI interrupt index 0 */
    IOWorkLoop *fWorkLoop;                         /*!< Event source workloop (lazy) */
    bool fInterruptsArmed;                         /*!< true after enable chain runs */
    bool fStopping;                                /*!< 2.0.226: stop() in progress — no deferred arming */
    bool fKickPending;                             /*!< 2.0.226: kickCommandSet2 skipped (lock busy) — retry needed */
    bool fFirstIrqSeen;                            /*!< 2.0.226: first master IRQ observed (IRQ path) */
    volatile bool fInIrqContext;                   /*!< 2.0.229: IRQ-servicing path active (no blocking) */
    bool fFirstIrqMarked;                          /*!< 2.0.226: irq:first-entry NVRAM marker written (thread ctx) */
    uint32_t fPendingMaster;                       /*!< filter snapshot of GEN11_GFX_MSTR_IRQ (primary ctx) */
    uint32_t fCsbReadPtr;                          /*!< next Gen11 CSB entry to drain (0..11) */
    uint32_t fLastHwspSeqno;                       /*!< last HWSP seqno observed by IRQ/ALIVE poll */
    bool fIrqFilterActive;                         /*!< true when MSI filter source owns the vector */

    /*
     * ─────────────────────────────────────
     *  Phase 5 — HW Acceleration Members
     * ─────────────────────────────────────
     */

    /* Ring Buffer Engines */
    MyIntelRing *fRingRCS;  /*!< Render Command Streamer ring */
    MyIntelRing *fRingBCS;  /*!< Blitter Command Streamer ring */
    MyIntelRing *fRingVCS;  /*!< Video Command Streamer ring (VCS0) */
    MyIntelRing *fRingVCS2; /*!< Second enumerated VDBOX ring (VCS2) */
    MyIntelRing *fRingVECS; /*!< Video Enhancement ring (VECS0, 0x1C8000) */

    /* Ring Callbacks — struct for ringCreate/Submit */
    MyIntelRingCallbacks *fRingCallbacks; /*!< Dynamically allocated callbacks */

    /* GEM Pool — simple tracking for allocated buffers
     *  (Phase 5: just track RCS + BCS ring buffers) */
    MyIntelGEMBuffer *fGemRingRCS;  /*!< GEM buffer for RCS ring */
    MyIntelGEMBuffer *fGemRingBCS;  /*!< GEM buffer for BCS ring */
    MyIntelGEMBuffer *fGemRingVCS;  /*!< GEM buffer for VCS ring */
    MyIntelGEMBuffer *fGemRingVCS2; /*!< GEM buffer for VCS2 ring */
    MyIntelGEMBuffer *fGemRingVECS; /*!< GEM buffer for VECS0 ring */

    /* Phase 5 init state */
    bool fAccelInitialized; /*!< true after initHardwareAcceleration() */

    /* Engine kick lock — serializes kickCommandSet2() between the IRQ
     * workloop thread and client (IOUserClient) threads. Non-recursive
     * IOLock: the public wrapper is the ONLY lock site; never nest.
     *
     * v3.3.4: the lock is NEVER freed during the kext lifetime (stop()/
     * free() only NULL-log it) — a freed lock re-enters the zone and a
     * concurrently-walking IRQ/client thread can read a recycled (garbage)
     * pointer → GPF (panic: kickCommandSet2 / vcsFlushPendingQueue,
     * fEngineLock=0xffff01aa…). Canaries + canonical-address check let
     * getEngineLock() detect corruption and fail safe with NULL. */
    uint32_t fEngineLockCanaryBefore; /*!< MYINTEL_ENGINE_LOCK_MAGIC_BEFORE */
    uint32_t _engineLockPad0;         /*!< explicit pad to keep fEngineLock 8-byte aligned */
    IOLock *fEngineLock;              /*!< valid until kext unload */
    IOLock *fGucMmioLock;             /*!< serializes GuC scratch-register transactions */
    IOLock *fVcsSubmitLock;           /*!< 5.0.424: serializes VCS ring submit + engineReset across clients (alloc in start, NEVER freed, same rule as fEngineLock) */
    uint64_t fEngineLockCanaryAfter;  /*!< MYINTEL_ENGINE_LOCK_MAGIC_AFTER (64-bit guard) */
    uint32_t _engineLockPad1;         /*!< guard pad */

    /* v3.3.4: validated accessor — returns NULL on canary mismatch or a
     * non-canonical pointer instead of handing a garbage lock to IOLock*. */
    IOLock *getEngineLock(void) const {
        if (fEngineLockCanaryBefore != MYINTEL_ENGINE_LOCK_MAGIC_BEFORE ||
            (uint32_t)fEngineLockCanaryAfter != MYINTEL_ENGINE_LOCK_MAGIC_AFTER ||
            ((uintptr_t)fEngineLock >> 48) != 0xFFFF) {
            IOLog("MyIntelGPU: getEngineLock() — CORRUPT (before=0x%08X lock=%p after=0x%08X) → NULL\n",
                  fEngineLockCanaryBefore, fEngineLock, (uint32_t)fEngineLockCanaryAfter);
            return NULL;
        }
        return fEngineLock;
    }

    /* v3.3.4: stop() in progress — client entry points (engineReset,
     * externalMethod dispatch) return kIOReturnNotReady instead of
     * walking a partially-torn-down provider. */
    bool isStopping(void) const { return fStopping; }

    /*
     * ─────────────────────────────────────
     *  Phase 6 — Power Management Members
     * ─────────────────────────────────────
     */
    volatile uint32_t *fForceWakeRegs; /*!< Forced wake MMIO base pointer */
    volatile int32_t fFWRefCount;      /*!< Force wake refcount (atomic; >0 ⟹ ACK confirmed) */
    IOLock *fFWLock;                   /*!< Serializes wake-poll transition (normal threads; IRQ path bypasses) */
    bool fFWPinned;                    /*!< Accel-init sticky forcewake ref held */
    bool fRC6Enabled;                  /*!< RC6 currently active */
    bool fRpsEnabled;                  /*!< Host RPS governor programmed (gen9 path) */
    uint32_t fRpsRp0Mhz;               /*!< Hardware RP0 (max) in MHz */
    uint32_t fRpsRp1Mhz;               /*!< Hardware RP1/RPe (efficient) in MHz */
    uint32_t fRpsRpnMhz;               /*!< Hardware RPn (min) in MHz */
    uint32_t fRpsReqMhz;               /*!< Frequency requested through RPNSWREQ */
    IOTimerEventSource *fRpsIdleTimer; /*!< drops the RP0 boost after the hold window */
    IOSimpleLock *fRpsLock;            /*!< IRQ-safe serialization of RPNSWREQ updates */
    void rpsSetRequestMhz(uint32_t mhz);
    void rpsIdleTimerFired(IOTimerEventSource *sender);
    static void sRpsIdleTimerFired(OSObject *owner, IOTimerEventSource *sender);
    bool fMediaFWHeld;                 /*!< Media (VDBOX/VEBOX) forcewake asserted */
    uint8_t fMediaFWMissCount;         /*!< Consecutive all-domain ACK misses (give up at 3) */

#if !MYINTEL_THIN_BRIDGE
    /* Accessor for IntelFramebuffer (for interrupt wiring) */
    IntelFramebuffer *getFramebuffer(void) const { return fFramebuffer; }
#endif

    /* GGTT total pages accessor (for accelerator diagnostics) */

#if !MYINTEL_THIN_BRIDGE
    /* Phase 6c — accelerator accessor */
    class MyIntelAccelerator *getAccelerator(void) const { return fAccelerator; }
#endif

    /*
     * ─────────────────────────────────────
     *  Phase 7 — Media Engine Members
     *  (MyIntelMedia.cpp)
     * ─────────────────────────────────────
     */
    bool initMediaEngines(void);
    void setMediaClockGating(void);
    void publishMediaProperties(void);
    bool startPhase7Media(void);
    /* A1/A6 read-only bring-up probe (GuC/WOPCM status + boot-FB overlap) */
    void probeGuCAndBootFB(void);
    /* Phase B step 1 (read-only, myfwprobe=1): firmware display truth on pipe A */
    void probeFirmwareDisplay(void);

    /* Phase 7 state */
    bool fMediaInitialized;     /*!< true after startPhase7Media() */
    uint32_t fVdboxDisableMask; /*!< unsupported/disabled VDBOX slots */
    uint32_t fActiveVdboxCount; /*!< number of available VDBOX */
    uint32_t fActiveVeboxCount; /*!< number of available VEBOX */
    /* VDBOX instance tracking — max 4 (RPL-P) */
    /* VEBOX instance tracking — max 2 (RPL-P) */
    /* These are defined in MyIntelMedia.hpp as opaque structs;
     * inline arrays here to keep the class layout self-contained. */
    struct {
        uint32_t mmioBase;
        uint32_t sfcBase;
        uint32_t auxInvReg;
        uint8_t index;
        bool hasSfc;
        bool enumerated;
    } fVdboxInstances[4];
    struct {
        uint32_t mmioBase;
        uint32_t auxInvReg;
        uint8_t index;
        bool enumerated;
    } fVeboxInstances[2];
};

#endif /* __MY_INTEL_GPU_HPP__ */
