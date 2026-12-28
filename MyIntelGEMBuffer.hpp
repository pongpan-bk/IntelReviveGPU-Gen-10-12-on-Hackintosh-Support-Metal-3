#ifndef __MY_INTEL_GEM_BUFFER_HPP__
#define __MY_INTEL_GEM_BUFFER_HPP__

#include <libkern/libkern.h>
#include <stdint.h>

/*
 * ─────────────────────────────────────────────
 *  Constants
 * ─────────────────────────────────────────────
 */

/* GGTT Page Size = 4KB */
#define GEM_PAGE_SHIFT 12
#define GEM_PAGE_SIZE (1ULL << GEM_PAGE_SHIFT) /* 4096 */
#define GEM_PAGE_MASK (GEM_PAGE_SIZE - 1)

/* Max buffer size — Phase 4.4 raised from 16MB to 256MB (64K pages)
 * so ML/OpenVINO workloads can use the GTT-addressed VRAM pool.
 * Not higher: gemBufferResolvePages() resolves one IOMemoryDescriptor
 * per page (3 IOKit calls), so 256MB ≈ 200K calls ≈ ~1s one-time cost. */
#define GEM_MAX_BUFFER_SIZE (256 * 1024 * 1024)
#define GEM_MAX_BUFFER_PAGES (GEM_MAX_BUFFER_SIZE / GEM_PAGE_SIZE)

/* 5.0.422: PPGTT identity-window ceiling, in pages.
 * = PPGTT_PT_PAGES (128) * 512 — the window MyIntelRing.hpp sizes as
 * PPGTT_WINDOW_SIZE (256MB). Every GGTT allocation must satisfy
 * startPage + pages <= GEM_PPGTT_WINDOW_PAGES, or lrcMapBatchPages()
 * rejects the buffer at engine submit time (VA == GGTT offset identity
 * map). Keep this in sync with PPGTT_PT_PAGES in MyIntelRing.hpp. */
#define GEM_PPGTT_WINDOW_PAGES 65536U

/* Boot framebuffer guard: GGTT [0, 8 MiB) is the firmware/BIOS boot
 * framebuffer window (A6 probe on RPL-U: boot FB GGTT [0, 0x7E9000), physical
 * 0x4C800000, Pipe A). GEM and ring allocations must NEVER land inside it or
 * they would overwrite the live eDP scanout. */
#define GEM_RESERVED_BOOT_FB_BYTES (8U << 20)
#define GEM_RESERVED_BOOT_FB_PAGES ((uint32_t)(GEM_RESERVED_BOOT_FB_BYTES >> GEM_PAGE_SHIFT))

/* Default ring buffer size = 16KB (4 pages) */
#define GEM_RING_SIZE 0x4000
#define GEM_RING_PAGES (GEM_RING_SIZE / GEM_PAGE_SIZE)

/* Default batch buffer size = 64KB (16 pages) */
#define GEM_BATCH_SIZE 0x10000
#define GEM_BATCH_PAGES (GEM_BATCH_SIZE / GEM_PAGE_SIZE)

/*
 * ─────────────────────────────────────────────
 *  PTE Flag Bits (Gen12+ / Xe)
 * ─────────────────────────────────────────────
 *
 *  Reference: Linux XE driver — xe_gtt_defs.h
 *    XE_PAGE_PRESENT    = BIT_ULL(0)     — Valid/Present bit
 *    XE_GGTT_PTE_DM     = BIT_ULL(1)     — Device Memory flag
 *    XELPG_GGTT_PTE_PAT0 = BIT_ULL(52)   — PAT index bit 0 (XELPG ONLY)
 *    XELPG_GGTT_PTE_PAT1 = BIT_ULL(53)   — PAT index bit 1 (XELPG ONLY)
 *    GEN12_GGTT_PTE_ADDR_MASK = GENMASK_ULL(45, 12) — GGTT physical mask
 *      (intel_gtt.h:100; the 51:12 mask above is the XE PPGTT variant,
 *       not the GGTT one — the value below is already 45:12)
 *
 *  ⚠️ Platform note: RPL-U / Iris Xe (0xA7AC) is Xe-LP-derived; the
 *  XELPG PAT-bit layout (bits 52-53) is NOT verified for this part.
 *  We assert PRESENT only and let hardware use PAT index 0 (cache mode
 *  programmed by firmware) until PRM confirms PAT encoding. Do NOT set
 *  GEM_PTE_PAT0/PAT1 for system-memory GGTT PTEs.
 *
 *  GGTT PTE Format (64-bit):
 *    63       45      12  11   1  0
 *    ┌────────┬──────────┬────┬───┬───┐
 *    │ 0      │ PhysAddr │PAT │DM │ V │
 *    └────────┴──────────┴────┴───┴───┘
 *      V   = Valid/Present (bit 0)
 *      DM  = Device Memory (bit 1)
 *      Phys = Physical address bits 12-45 (GEN12_GGTT_PTE_ADDR_MASK)
 */
#define GEM_PTE_PRESENT (1ULL << 0)             /* Valid/Present (bit 0) */
#define GEM_PTE_DM      (1ULL << 1)             /* Device Memory (bit 1) */
#define GEM_PTE_ADDR_MASK 0x00003FFFFFFFF000ULL /* Physical page mask: bits 45:12 (GEN12_GGTT_PTE_ADDR_MASK) */
#define GEM_PTE_PAT_MASK (0x1FF << 2)          /* PAT index field: bits 11:2 */

/* PAT Index values ALREADY shifted into bits 11:2 — OR directly into the
 * cacheBits argument of gemBufferMakePTE(). (Previously raw 0..3, which
 * silently landed in the PPN-adjacent flag bits if ever used.) */
#define GEM_PAT_WB (0U << 2) /* Write-Back (LLC-coherent, default) */
#define GEM_PT_WC (1U << 2)  /* Write-Combining */
#define GEM_PAT_UC (2U << 2) /* Uncached */
#define GEM_PAT_WT (3U << 2) /* Write-Through */

/*
 * Gen12 64-bit PTE builder — produces a valid GGTT PTE given a DMA
 * physical address and cache/cache-attr bits.
 *
 * @param dmaAddr  Physical address as seen by GT (page-aligned, 4KB)
 * @param cacheBits Cache/PAT attribute bits (e.g. GEM_PTE_SYSTEM_DEFAULT)
 * @return 64-bit PTE ready to be written to GGTT shadow memory (SMram)
 */
static inline uint64_t gemBufferMakePTE_gen12(uint64_t dmaAddr, uint64_t cacheBits) {
    /* Bits 63:12 = physical page address (52-bit PPN, page-aligned at 4KB) */
    uint64_t pte = (dmaAddr & GEM_PTE_ADDR_MASK);

    /* Bits 11:2 = PAT index/cache attributes */
    pte |= (cacheBits & GEM_PTE_PAT_MASK);

    /* Bit 1 = Device Memory (DM) — for stolen/VRAM */
    /* Bit 0 = Valid/Present (V) */
    pte |= GEM_PTE_PRESENT;

    return pte;
}
#define GEM_PTE_SYSTEM_DEFAULT (GEM_PTE_PRESENT)              /* system RAM, PAT 0 (WB) */
#define GEM_PTE_DEVICE_DEFAULT (GEM_PTE_PRESENT | GEM_PTE_DM) /* device memory */

/*
 * ─────────────────────────────────────────────
 *  GEM Buffer Object Flags
 * ─────────────────────────────────────────────
 */
#define GEM_FLAG_CPU_READ (1U << 0)
#define GEM_FLAG_CPU_WRITE (1U << 1)
#define GEM_FLAG_GPU_READ (1U << 2)
#define GEM_FLAG_GPU_WRITE (1U << 3)
#define GEM_FLAG_RING (1U << 4)   /* Ring buffer (pinned) */
#define GEM_FLAG_BATCH (1U << 5)  /* Batch buffer */
#define GEM_FLAG_PINNED (1U << 6) /* Permanently pinned in GGTT */

/*
 * GGTT lifecycle state (set/cleared by bind/unbind + plane/engine owners):
 *   MAPPED    — PTEs written + barrier + TLB invalidate completed; safe for
 *               plane/engine to consume. Set ONLY inside bind, after the
 *               invalidate-by-contract sequence.
 *   SCANOUT   — a plane is actively scanning this buffer (programPlane).
 *   IN_FLIGHT — engine batch/context references it (retire before unbind).
 *   RETIRING  — destroy requested but still referenced; unbind deferred.
 */
#define GEM_STATE_MAPPED (1U << 1)
#define GEM_STATE_SCANOUT (1U << 2)
#define GEM_STATE_IN_FLIGHT (1U << 3)
#define GEM_STATE_RETIRING (1U << 4)

/*
 * ─────────────────────────────────────────────
 *  MyIntelGEMBuffer Structure
 * ─────────────────────────────────────────────
 *
 *  POD struct — no constructor/destructor (IOKit C++ constraints)
 * helper functions
 */
typedef struct {
    uint32_t size;  /* buffer (bytes) */
    uint32_t pages; /* pages */

    uint32_t ggttOffset; /* GGTT offset (offset in GGTT address space) */
                         /* = pageIndex * GEM_PAGE_SIZE */
    uint32_t flags;      /* GEM_FLAG_* */
    uint32_t state;      /* GEM_STATE_* lifecycle (MAPPED/SCANOUT/...) */
    uint32_t bindSeq;    /* GGTT telemetry seq of last successful bind —
                          * [PLANE] logs carry it so a parser can
                          * correlate present/retire with bind/invalidate
                          * ordering (0 = never bound) */

    /* Physical pages */
    void *cpuAddr;       /* Kernel virtual address */
    uint64_t physAddr;   /* Physical address of page 0 — IOMallocAligned
                          * is NOT guaranteed physically contiguous, so
                          * per-page addresses live in pagesPhys[] */
    uint64_t *pagesPhys; /* Per-page physical addresses (pages entries,
                          * NULL until resolved). PTE mapping MUST use
                          * these — NEVER physAddr + i*PAGE */

    /* Plane scanout snapshot (set by MyIntelGPU::programPlane) — used to
     * restore the previous plane state when this buffer is destroyed, so a
     * client exiting cannot leave the plane pointing at freed GGTT (which
     * blacks out the panel). Original PLANE_A_BASE + *_OFFSET values. */
    bool planeBound;           /* true if this buffer was bound to a plane */
    uint32_t planeSavedCtl;    /* original PLANE_CTL  (pre-program) */
    uint32_t planeSavedStride; /* original PLANE_STRIDE */
    uint32_t planeSavedSize;   /* original PLANE_SIZE   */
    uint32_t planeSavedSurf;   /* original PLANE_SURF   */
    /* NV12 (multi-plane) scanout extra snapshot — set only by
     * MyIntelGPU::programPlaneNV12(). restorePlane() writes these back
     * only when planeIsNV12 is true (XRGB paths never touch them). */
    bool planeIsNV12;             /* true if bound via programPlaneNV12() */
    uint32_t planeSavedColorCtl;  /* original PLANE_COLOR_CTL */
    uint32_t planeSavedOffset;    /* original PLANE_OFFSET  */
    uint32_t planeSavedAuxDist;   /* original PLANE_AUX_DIST  */
    uint32_t planeSavedAuxOffset; /* original PLANE_AUX_OFFSET */

    /* Debug */
    uint32_t magic; /* Magic number for validation */
} MyIntelGEMBuffer;

/* Magic number for buffer validation */
#define GEM_BUFFER_MAGIC 0x47454D42 /* "GEMB" */

/*!
 * @brief  Invoke GGTT TLB invalidate via writeReg32 callback
 *
 * @param writeReg32Func  function pointer (MyIntelGPU::writeReg32)
 * @param ggttInvalidOffset  register offset = GFX_FLSH_CNTL_GEN6 (0x101008)
 */
#ifndef MY_INTEL_WRITE_REG_32_FUNC
#define MY_INTEL_WRITE_REG_32_FUNC
typedef void (*WriteReg32Func)(void *context, uint32_t offset, uint32_t value);
#endif /* MY_INTEL_WRITE_REG_32_FUNC */

/*!
 * @brief GGTT TLB invalidate callback — invalidate-by-contract.
 *
 * Invoked by gemBufferBindToGGTT()/gemBufferUnbindFromGGTT()/gemBufferDestroy()
 * AFTER the PTE batch write + OSSynchronizeIO() barrier, so NO PTE mutation
 * can escape without a following TLB invalidate — callers must never need to
 * remember to flush manually (owner layer wires this to
 * MyIntelGPU::ggttInvalidateTrampoline, which runs the full
 * write GFX_FLSH_CNTL_EN + posting-read protocol).
 *
 * The callback may be NULL only when gsmPtr is NULL (CPU-only buffer, no
 * PTE written); passing NULL with a real gsmPtr logs a stale-TLB warning.
 */
/* Two-phase invalidate (5.0.421): BEGIN acquires forcewake (retry inside;
 * false = abort before touching any PTE), END writes GT+VCS0+BCS0 TLB
 * regs, polls done bits, releases the wake. Pairs bracket the PTE
 * mutation they guard (unbind: BEGIN → clear PTEs → barrier → END). */
#define GGTT_INV_BEGIN 0
#define GGTT_INV_END 1
typedef bool (*GGTTInvalidateFunc)(void *context, int phase);
void gemBufferGGTTInvalidate(WriteReg32Func writeReg32Func, void *context, uint32_t ggttInvalidOffset);

/*
 * ─────────────────────────────────────────────
 *  Buffer Object Helper Functions
 * ─────────────────────────────────────────────
 *
 * : create → destroy
 * C-style function ( exceptions / RTTI)
 */

/*!
 * @brief GEM buffer — allocate pages + bind GGTT ( aperture )
 *
 * @param size buffer (byte) — align GEM_PAGE_SIZE
 * @param flags     GEM_FLAG_* (CPU/GPU access flags)
 * @param gsmPtr pointer GTT Stolen Memory (fGsm) PTE write
 * @param gttTotal  GGTT total entries (fGttTotal) — limit
 * @param apertureVA Virtual address BAR2 aperture ( NULL)
 * @param apertureSize aperture (byte)
 * @param invalidateFn GGTT TLB invalidate callback (invalidate-by-contract —
 *        invoked after PTE writes + barrier inside bind; may be NULL only
 *        when gsmPtr is NULL)
 * @param invalidateCtx context passed to invalidateFn
 *
 * @return MyIntelGEMBuffer* — buffer object NULL failed
 * free gemBufferDestroy()
 */
MyIntelGEMBuffer *gemBufferCreate(uint32_t size, uint32_t flags, uint32_t *gsmPtr, uint32_t gttTotal, void *apertureVA,
                                  uint64_t apertureSize, GGTTInvalidateFunc invalidateFn, void *invalidateCtx);

/*!
 * @brief GEM buffer — unbind GGTT + free pages
 *
 * @param buf       buffer object (may be NULL)
 * @param gsmPtr pointer GTT Stolen Memory (fGsm)
 * @param invalidateFn GGTT TLB invalidate callback (invalidate-by-contract —
 *        invoked after PTE clear + barrier inside unbind)
 * @param invalidateCtx context passed to invalidateFn
 */
void gemBufferDestroy(MyIntelGEMBuffer *buf, uint32_t *gsmPtr, GGTTInvalidateFunc invalidateFn, void *invalidateCtx);

/*!
 * @brief Bind buffer GGTT — PTE page
 *
 * bind (unbind )
 * invalidate-by-contract: PTE writes + OSSynchronizeIO() + invalidateFn()
 * completed before this returns — caller must NOT need a manual
 * ggttInvalidate() afterwards.
 *
 * @param buf       buffer object
 * @param gsmPtr pointer GTT Stolen Memory (fGsm)
 * @param gttTotal  GGTT total entries
 * @param invalidateFn GGTT TLB invalidate callback (may be NULL only with
 *        NULL gsmPtr)
 * @param invalidateCtx context passed to invalidateFn
 * @return true = success
 */
bool gemBufferBindToGGTT(MyIntelGEMBuffer *buf, uint32_t *gsmPtr, uint32_t gttTotal, GGTTInvalidateFunc invalidateFn,
                         void *invalidateCtx);

/*!
 * @brief Unbind buffer GGTT — clear PTE
 *
 * invalidate-by-contract: PTE clears + OSSynchronizeIO() + invalidateFn()
 * completed before this returns.
 *
 * @param buf       buffer object
 * @param gsmPtr pointer GTT Stolen Memory (fGsm)
 * @param gttTotal  GGTT total entries
 * @param invalidateFn GGTT TLB invalidate callback (may be NULL only with
 *        NULL gsmPtr)
 * @param invalidateCtx context passed to invalidateFn
 */
bool gemBufferUnbindFromGGTT(MyIntelGEMBuffer *buf, uint32_t *gsmPtr, uint32_t gttTotal,
                             GGTTInvalidateFunc invalidateFn, void *invalidateCtx);

/*!
 * @brief Scan GGTT PTE table free page block
 *
 * (Simple linear scan — Phase 5 optimize)
 *
 * @param gsmPtr pointer GTT Stolen Memory (fGsm)
 * @param gttTotal  GGTT total entries
 * @param pages pages
 * @return page index (0 = invalid/full) 0
 */
uint32_t gemBufferFindFreeRegion(const uint32_t *gsmPtr, uint32_t gttTotal, uint32_t pages);

/* 5.0.424: count PRESENT GGTT pages inside the PPGTT identity window,
 * excluding freed slots (scratch PTE, except the scratch page itself).
 * Stats-only: unlocked torn sample self-corrects on the next poll. */
uint32_t gemBufferUsedPages(const uint32_t *gsmPtr, uint32_t gttTotal);

/*!
 * @brief Mark GGTT page range free (clear PTEs to the scratch PTE)
 *
 * @param gsmPtr pointer GTT Stolen Memory (fGsm)
 * @param startPage index page
 * @param pages pages
 * @param gttTotal total GGTT entries — range is clamped to it
 *        (gen8_ggtt_clear_range semantics); 0 = unbounded (legacy
 *        gemBufferDestroy path, which passes 0 through unbind)
 */
void gemBufferClearPTEs(uint32_t *gsmPtr, uint32_t startPage, uint32_t pages, uint32_t gttTotal);

/* Textbook scratch PTE (gt/intel_ggtt.c setup_scratch_page +
 * gen8_ggtt_clear_range): cleared entries point at a scratch page
 * (phys|PRESENT) instead of 0 (not-present), so HW prefetch past a
 * freed buffer does not fault. Set once at GGTT init; 0 = legacy
 * not-present clears (before scratch allocation). */
void gemBufferSetScratchPte(uint64_t scratchPte);

/* Same, plus the scratch buffer's own GGTT page index: the free-region scan
 * treats scratch-valued PTEs as free EXCEPT that page (its PTE carries the
 * same value by construction). Pass 0xFFFFFFFF when the page is unknown. */
void gemBufferSetScratch(uint64_t scratchPte, uint32_t scratchPage);

/*!
 * @brief Bind EXTERNAL physical pages into GGTT (no GEM buffer ownership).
 *
 * Maps an arbitrary caller-supplied array of physical (GT/DMA) page addresses
 * into a free GGTT region: one PTE per page + OSSynchronizeIO() barrier + TLB
 * invalidate (invalidate-by-contract, identical sequence to
 * gemBufferBindToGGTT). Gives memory this driver does NOT own (e.g. a
 * userspace-owned IOSurface / shared buffer) a GGTT address so the display
 * plane can scan it out or the BCS blitter can address it.
 *
 * @param pagesPhys  per-page physical addresses (pageCount entries)
 * @param pageCount  number of pages
 * @param gsmPtr     GTT Stolen Memory (fGsm) — PTE table
 * @param gttTotal   GGTT total entries
 * @param invalidateFn invalidate-by-contract callback (may be NULL only with NULL gsmPtr)
 * @param invalidateCtx context passed to invalidateFn
 * @return ggttOffset in bytes on success; 0 on failure (bad args / no free region)
 */
uint32_t ggttBindExternalPages(const uint64_t *pagesPhys, uint32_t pageCount, uint32_t *gsmPtr, uint32_t gttTotal,
                               GGTTInvalidateFunc invalidateFn, void *invalidateCtx);

/*!
 * @brief Clear GGTT PTEs for an externally-bound region + TLB invalidate.
 *
 * Counterpart of ggttBindExternalPages(). Caller MUST have stopped any engine
 * or plane use of the range first — invalidate alone does not make an active
 * scanout safe (same contract as gemBufferUnbindFromGGTT).
 *
 * @param ggttOffset  byte offset returned by ggttBindExternalPages()
 * @param pageCount   pages originally bound
 * @param gsmPtr      GTT Stolen Memory (fGsm)
 * @param gttTotal    GGTT entries (pages) of the aperture; 0 = unbounded clamp.
 *                    Pass the real total: an offset/count pair that runs past
 *                    the aperture would otherwise clear a neighbour's PTEs.
 * @param invalidateFn invalidate-by-contract callback (may be NULL only with NULL gsmPtr)
 * @param invalidateCtx context passed to invalidateFn
 * @return true on success
 */
bool ggttUnbindExternalPages(uint32_t ggttOffset, uint32_t pageCount, uint32_t *gsmPtr, uint32_t gttTotal,
                             GGTTInvalidateFunc invalidateFn, void *invalidateCtx);

static inline uint64_t gemBufferMakePTE(uint64_t dmaAddr, uint64_t cacheBits) {
    /*
     * PTE = (dma_addr >> 12) << 12 | flags
     *
     * XE driver format: dmaAddr | XE_PAGE_PRESENT
     * Physical address is already page-aligned (4KB),
     * so we just OR in the flags.
     *
     * Reference: xe_ggtt.c xelp_ggtt_pte_flags()
     *
     * NOTE: caller passes the DMA address as seen by the GT (from
     * IOMemoryDescriptor::getPhysicalSegment), not a raw CPU physAddr —
     * identical unless VT-d/IOMMU remaps.
     */
    uint64_t pte = (dmaAddr & GEM_PTE_ADDR_MASK) | cacheBits;

#if DEBUG
    /* Validation (debug builds only — zero cost in release) */
    if ((dmaAddr & GEM_PAGE_MASK) != 0) {
        IOLog("GEMBuf: PTE ERROR — dmaAddr 0x%llX not 4KB-aligned\n", dmaAddr);
    }
    if ((dmaAddr & ~GEM_PTE_ADDR_MASK) != 0) {
        IOLog("GEMBuf: PTE ERROR — dmaAddr 0x%llX has bits outside mask 0x%llX\n", dmaAddr, GEM_PTE_ADDR_MASK);
    }
    if ((cacheBits & GEM_PTE_ADDR_MASK) != 0) {
        IOLog("GEMBuf: PTE ERROR — cacheBits 0x%llX overlaps address field\n", cacheBits);
    }
#endif
    return pte;
}

/*!
 * @brief Align size page boundary
 */
static inline uint32_t gemBufferAlignSize(uint32_t size) { return (size + GEM_PAGE_MASK) & ~GEM_PAGE_MASK; }

/*!
 * @brief  Convert size to page count
 */
static inline uint32_t gemBufferPageCount(uint32_t size) { return gemBufferAlignSize(size) >> GEM_PAGE_SHIFT; }

#endif /* __MY_INTEL_GEM_BUFFER_HPP__ */
