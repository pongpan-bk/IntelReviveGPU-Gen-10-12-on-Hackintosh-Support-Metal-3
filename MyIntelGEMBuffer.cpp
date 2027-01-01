#include "MyIntelGEMBuffer.hpp"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/libkern.h>
#include "myintel_debuglog.h"

/*
 * ─────────────────────────────────────────────
 *  Debug Logging
 * ─────────────────────────────────────────────
 * IOLog + prefix "GEMBuf" grep
 */
#define GEM_DEBUG(str, ...) \
    do { \
        if (!myIntelDebugLogEnabled()) break; \
        IOLog("GEMBuf: " str "\n", ##__VA_ARGS__); \
    } while (0)

#if 0
#define GEM_TRACE(str, ...) \
    do { \
        IOLog("GEMBuf: " str "\n", ##__VA_ARGS__); \
    } while (0)
#else
#define GEM_TRACE(str, ...) \
    do { \
    } while (0)
#endif

/*
 * GGTT operation sequence counter — telemetry per audit.
 *
 * Every bind/unbind/destroy consumes a monotonically increasing sequence
 * number, and every PTE-mutation log line carries it, so dmesg parses into
 * correlated groups:
 *
 *   [GGTT] seq=N bind buf=X → PTE batch + barrier
 *   [GGTT] seq=N bind invalidate...        ← trampoline → GFX_FLSH_CNTL write
 *   [GGTT] seq=N bind complete — MAPPED
 *   [GGTT] seq=N unbind / destroy / refused
 *
 * Not atomic by design — GEM ops are serialized on the owning workloop in
 * practice; a torn read only mislabels a debug line, it can never corrupt
 * state.
 */
static uint32_t gGgttSeq = 0;

/*
 * ─────────────────────────────────────────────
 *  Forward Declarations (internal)
 * ─────────────────────────────────────────────
 */
static bool gemBufferAllocPages(MyIntelGEMBuffer *buf);
static void gemBufferFreePages(MyIntelGEMBuffer *buf);
static bool gemBufferResolvePages(MyIntelGEMBuffer *buf);

/*
 * ─────────────────────────────────────────────
 *  Public API
 * ─────────────────────────────────────────────
 */

MyIntelGEMBuffer *gemBufferCreate(uint32_t size, uint32_t flags, uint32_t *gsmPtr, uint32_t gttTotal, void *apertureVA,
                                  uint64_t apertureSize, GGTTInvalidateFunc invalidateFn, void *invalidateCtx) {
    GEM_TRACE("gemBufferCreate: size=%u flags=0x%X", size, flags);

    /* Validate size */
    if (size == 0 || size > GEM_MAX_BUFFER_SIZE) {
        GEM_DEBUG("ERROR: invalid size %u (max %u)", size, GEM_MAX_BUFFER_SIZE);
        return NULL;
    }

    /* Allocate buffer struct (from kernel heap) */
    MyIntelGEMBuffer *buf = (MyIntelGEMBuffer *)IOMalloc(sizeof(MyIntelGEMBuffer));
    if (!buf) {
        GEM_DEBUG("ERROR: failed to allocate GEM buffer struct");
        return NULL;
    }

    /* Zero-initialize */
    bzero(buf, sizeof(MyIntelGEMBuffer));

    buf->magic = GEM_BUFFER_MAGIC;
    buf->size = gemBufferAlignSize(size);
    buf->pages = gemBufferPageCount(size);
    buf->flags = flags | GEM_FLAG_CPU_WRITE;
    buf->cpuAddr = NULL;
    buf->physAddr = 0;
    buf->ggttOffset = 0;
    buf->state = 0;

    /* Allocate physical pages */
    if (!gemBufferAllocPages(buf)) {
        GEM_DEBUG("ERROR: gemBufferAllocPages failed");
        IOFree(buf, sizeof(MyIntelGEMBuffer));
        return NULL;
    }

    /* Bind to GGTT (if GGTT is available). Invalidates TLB internally after
     * the PTE batch (invalidate-by-contract) — MAPPED set only after that. */
    if (gsmPtr && gttTotal > 0) {
        bool bound = gemBufferBindToGGTT(buf, gsmPtr, gttTotal, invalidateFn, invalidateCtx);
        if (!bound) {
            /* Transient GGTT crunch: XGDR unmap terminates the provider client
             * asynchronously (MyIntelAccel.cpp ioctlGemUnmap), so the previous
             * buffer's PTEs can still be occupied when the next map arrives.
             * Retry briefly instead of silently returning a CPU-only buffer
             * that later fails MapGTT with kIOReturnNotReady. Bounded: 20 x 1ms. */
            for (uint32_t retry = 0; retry < 20; retry++) {
                IOSleep(1);
                bound = gemBufferBindToGGTT(buf, gsmPtr, gttTotal, invalidateFn, invalidateCtx);
                if (bound)
                    break;
            }
        }
        if (!bound) {
            GEM_DEBUG("WARNING: GGTT bind failed after retries — CPU-only buffer");
            /* Continue — buffer still usable from CPU side */
        }
    }

    /* CPU-side mapping: already via cpuAddr from IOMallocAligned */

    GEM_DEBUG("gemBufferCreate: OK size=%u pages=%u cpu=%p phys=%llX ggtt=%X state=%X", buf->size, buf->pages,
              buf->cpuAddr, buf->physAddr, buf->ggttOffset, buf->state);

    return buf;
}

void gemBufferDestroy(MyIntelGEMBuffer *buf, uint32_t *gsmPtr, GGTTInvalidateFunc invalidateFn, void *invalidateCtx) {
    if (!buf || buf->magic != GEM_BUFFER_MAGIC) {
        return;
    }

    uint32_t seq = ++gGgttSeq;
    GEM_DEBUG("[GGTT] seq=%u destroy buf=%p size=%u", seq, buf, buf->size);

    /* Unbind from GGTT first — clears PTEs + TLB-invalidates internally
     * (invalidate-by-contract), so no stale translation can survive the
     * backing free below. */
    if (gsmPtr && buf->ggttOffset != 0) {
        if (!gemBufferUnbindFromGGTT(buf, gsmPtr, 0, invalidateFn, invalidateCtx)) {
            /* 5.0.421 fail-closed: invalidate failed or unbind refused
             * (SCANOUT/IN_FLIGHT) — retain pages+struct with the slot
             * still occupied instead of freeing into a stale-TLB window. */
            GEM_DEBUG("ERROR: [GGTT] seq=%u destroy quarantined — unbind/invalidate failed (buf=%p ggtt=0x%X).", seq, buf, buf->ggttOffset);
            return;
        }
    }

    /* Free physical pages */
    gemBufferFreePages(buf);

    /* Invalidate magic */
    buf->magic = 0;

    /* Free struct */
    IOFree(buf, sizeof(MyIntelGEMBuffer));

    GEM_TRACE("gemBufferDestroy: OK");
}

bool gemBufferBindToGGTT(MyIntelGEMBuffer *buf, uint32_t *gsmPtr, uint32_t gttTotal, GGTTInvalidateFunc invalidateFn,
                         void *invalidateCtx) {
    if (!buf || !gsmPtr)
        return false;
    if (buf->magic != GEM_BUFFER_MAGIC)
        return false;
    if (buf->physAddr == 0)
        return false;

    GEM_TRACE("gemBufferBindToGGTT: buf=%p pages=%u", buf, buf->pages);

    /* bind → unbind */
    if (buf->ggttOffset != 0) {
        if (!gemBufferUnbindFromGGTT(buf, gsmPtr, gttTotal, invalidateFn, invalidateCtx))
            return false; /* still mapped — refuse to double-bind */
    }

    /* free region GGTT */
    uint32_t pageIdx = gemBufferFindFreeRegion(gsmPtr, gttTotal, buf->pages);
    if (pageIdx == 0) {
        GEM_DEBUG("ERROR: no free GGTT region (%u pages)", buf->pages);
        return false;
    }

    buf->ggttOffset = pageIdx * GEM_PAGE_SIZE;

    /*
     * Write PTEs — one per page
     */
    volatile uint64_t *gsm64 = (volatile uint64_t *)gsmPtr;

    for (uint32_t i = 0; i < buf->pages; i++) {
        /* Per-page PTE — use pagesPhys[], NEVER physAddr + i*PAGE */
        uint64_t pte = gemBufferMakePTE(buf->pagesPhys[i], GEM_PTE_SYSTEM_DEFAULT);

        /* writeq() — atomic 64-bit write on x86_64 */
        gsm64[pageIdx + i] = pte;
    }

    /* One barrier for the whole batch */
    OSSynchronizeIO();

    uint32_t seq = ++gGgttSeq;
    buf->bindSeq = seq; /* correlatable with [PLANE] present/retire logs */
    GEM_DEBUG("[GGTT] seq=%u bind buf=%p ggtt=0x%X pages=%u", seq, buf, buf->ggttOffset, buf->pages);

    /* Invalidate-by-contract: no PTE mutation escapes without a TLB
     * invalidate. MAPPED is published only AFTER invalidate completes. */
    if (invalidateFn) {
        GEM_DEBUG("[GGTT] seq=%u bind invalidate...", seq);
        if (!invalidateFn(invalidateCtx, GGTT_INV_BEGIN)) {
            /* 5.0.421 fail-closed: roll PTEs back, publish nothing. */
            gemBufferClearPTEs(gsmPtr, pageIdx, buf->pages, gttTotal);
            buf->ggttOffset = 0;
            GEM_DEBUG("ERROR: [GGTT] seq=%u bind invalidate failed — rolled back (buf=%p)", seq, buf);
            return false;
        }
        invalidateFn(invalidateCtx, GGTT_INV_END);
        GEM_DEBUG("[GGTT] seq=%u bind complete — MAPPED", seq);
    } else {
        GEM_DEBUG("WARNING: bind without invalidateFn — stale TLB risk (buf=%p)", buf);
    }
    buf->state |= GEM_STATE_MAPPED;

    GEM_TRACE("gemBufferBindToGGTT: OK — ggttOffset=0x%X phys=0x%llX", buf->ggttOffset, buf->physAddr);

    return true;
}

bool gemBufferUnbindFromGGTT(MyIntelGEMBuffer *buf, uint32_t *gsmPtr, uint32_t gttTotal,
                             GGTTInvalidateFunc invalidateFn, void *invalidateCtx) {
    if (!buf || !gsmPtr)
        return false;
    if (buf->ggttOffset == 0)
        return true; /* already unbound — idempotent success */

    uint32_t seq = ++gGgttSeq;

    /* Refuse to clear PTEs while a plane is still scanning this buffer.
     * Caller must restorePlane()/wait-for-latch FIRST — ggttInvalidate()
     * alone does NOT make freeing an active scanout safe. */
    if (buf->state & GEM_STATE_SCANOUT) {
        GEM_DEBUG("ERROR: [GGTT] seq=%u unbind refused — buffer still SCANOUT "
                  "(buf=%p ggtt=0x%X). restorePlane() required before destroy.",
                  seq, buf, buf->ggttOffset);
        return false;
    }
    if (buf->state & GEM_STATE_IN_FLIGHT) {
        GEM_DEBUG("ERROR: [GGTT] seq=%u unbind refused — buffer still IN_FLIGHT "
                  "(buf=%p ggtt=0x%X). Retire/fence before unbind.",
                  seq, buf, buf->ggttOffset);
        return false;
    }

    GEM_DEBUG("[GGTT] seq=%u unbind buf=%p ggtt=0x%X pages=%u", seq, buf, buf->ggttOffset, buf->pages);

    /* 5.0.421 correct MMU order: acquire forcewake FIRST as the
     * fail-closed gate (on failure return with PTEs and pages fully
     * untouched — slot quarantined), then clear PTEs while the wake
     * is held, posting-read the last cleared entry (clearPTEs already
     * ends in OSSynchronizeIO), and only THEN knock the GT/VCS0/BCS0
     * TLB regs + release the wake. Flushing before the PTE clear
     * would leave no flush after it — a stale-TLB window on reuse. */
    if (invalidateFn) {
        GEM_DEBUG("[GGTT] seq=%u unbind invalidate...", seq);
        if (!invalidateFn(invalidateCtx, GGTT_INV_BEGIN)) {
            GEM_DEBUG("ERROR: [GGTT] seq=%u unbind wake-acquire failed — slot quarantined, PTE untouched (buf=%p ggtt=0x%X)", seq, buf, buf->ggttOffset);
            return false;
        }
    } else {
        GEM_DEBUG("WARNING: unbind without invalidateFn — stale TLB risk (buf=%p)", buf);
    }
    uint32_t startPage = buf->ggttOffset >> GEM_PAGE_SHIFT;
    gemBufferClearPTEs(gsmPtr, startPage, buf->pages, gttTotal);
    (void)((volatile uint64_t *)gsmPtr)[startPage + buf->pages - 1]; /* posting readback */
    if (invalidateFn) {
        invalidateFn(invalidateCtx, GGTT_INV_END);
        GEM_DEBUG("[GGTT] seq=%u unbind complete — unmapped", seq);
    }
    buf->state &= ~GEM_STATE_MAPPED;
    buf->ggttOffset = 0;
    return true;
}

/*
 * ─────────────────────────────────────────────
 *  External (non-GEM) GGTT binding
 * ─────────────────────────────────────────────
 *  Same PTE-write + barrier + invalidate sequence as gemBufferBindToGGTT,
 *  but for caller-owned physical pages. Allocates/frees NO pages and touches
 *  no MyIntelGEMBuffer. Used to give userspace-owned memory a GGTT address.
 */
uint32_t ggttBindExternalPages(const uint64_t *pagesPhys, uint32_t pageCount, uint32_t *gsmPtr, uint32_t gttTotal,
                               GGTTInvalidateFunc invalidateFn, void *invalidateCtx) {
    if (!gsmPtr || !pagesPhys || gttTotal == 0 || pageCount == 0) {
        return 0;
    }

    uint32_t pageIdx = gemBufferFindFreeRegion(gsmPtr, gttTotal, pageCount);
    if (pageIdx == 0) {
        GEM_DEBUG("ERROR: ggttBindExternalPages: no free GGTT region (%u pages)", pageCount);
        return 0;
    }

    const uint32_t ggttOffset = pageIdx * GEM_PAGE_SIZE;
    const uint32_t seq = ++gGgttSeq;

    volatile uint64_t *gsm64 = (volatile uint64_t *)gsmPtr;
    for (uint32_t i = 0; i < pageCount; i++) {
        gsm64[pageIdx + i] = gemBufferMakePTE(pagesPhys[i], GEM_PTE_SYSTEM_DEFAULT);
    }

    /* One barrier for the whole batch */
    OSSynchronizeIO();

    GEM_DEBUG("[GGTT] seq=%u bind ggtt=0x%X pages=%u", seq, ggttOffset, pageCount);

    if (invalidateFn) {
        GEM_DEBUG("[GGTT] seq=%u bind invalidate...", seq);
        if (!invalidateFn(invalidateCtx, GGTT_INV_BEGIN)) {
            /* 5.0.421 fail-closed: roll PTEs back, report failure as 0. */
            gemBufferClearPTEs(gsmPtr, pageIdx, pageCount, gttTotal);
            GEM_DEBUG("ERROR: [GGTT] seq=%u bind invalidate failed — rolled back (ggtt=0x%X)", seq, ggttOffset);
            return 0;
        }
        invalidateFn(invalidateCtx, GGTT_INV_END);
        GEM_DEBUG("[GGTT] seq=%u bind complete — MAPPED", seq);
    } else {
        GEM_DEBUG("WARNING: bind without invalidateFn — stale TLB risk (ggtt=0x%X)", ggttOffset);
    }

    return ggttOffset;
}

bool ggttUnbindExternalPages(uint32_t ggttOffset, uint32_t pageCount, uint32_t *gsmPtr, uint32_t gttTotal,
                             GGTTInvalidateFunc invalidateFn, void *invalidateCtx) {
    if (!gsmPtr || ggttOffset == 0 || pageCount == 0) {
        return false;
    }

    const uint32_t seq = ++gGgttSeq;
    /* 5.0.421 correct MMU order (as in gemBufferUnbindFromGGTT):
     * acquire wake first (fail-closed, PTEs untouched on failure),
     * clear PTEs + posting readback, then TLB flush + release. */
    if (invalidateFn) {
        GEM_DEBUG("[GGTT] seq=%u extern-unbind invalidate...", seq);
        if (!invalidateFn(invalidateCtx, GGTT_INV_BEGIN)) {
            GEM_DEBUG("ERROR: [GGTT] seq=%u extern-unbind wake-acquire failed — quarantined, PTE untouched (ggtt=0x%X)", seq, ggttOffset);
            return false;
        }
    } else {
        GEM_DEBUG("WARNING: extern-unbind without invalidateFn — stale TLB risk (ggtt=0x%X)", ggttOffset);
    }

    const uint32_t startPage = ggttOffset >> GEM_PAGE_SHIFT;
    /* W1: bounded clear. gttTotal is the real aperture size in pages, so a
     * stale/oversized pageCount can no longer wipe a neighbour's PTEs. */
    gemBufferClearPTEs(gsmPtr, startPage, pageCount, gttTotal);
    (void)((volatile uint64_t *)gsmPtr)[startPage + pageCount - 1]; /* posting readback */
    if (invalidateFn) {
        invalidateFn(invalidateCtx, GGTT_INV_END);
        GEM_DEBUG("[GGTT] seq=%u extern-unbind complete — unmapped", seq);
    }

    return true;
}

/* Generic single-register invalidate helper (no live callers — the real
 * Gen12 path is MyIntelGPU::ggttInvalidate, which writes
 * GEN12_GUC_TLB_INV_CR under forcewake). Textbook: GFX_FLSH_CNTL_GEN6 is
 * the pre-Gen11 WC-mapped flush (gen8_ggtt_invalidate is a no-op for
 * GRAPHICS_VER >= 11); on Gen12 the fallback is GEN12_GUC_TLB_INV_CR.
 * The offset is the caller's responsibility. */
void gemBufferGGTTInvalidate(WriteReg32Func writeReg32Func, void *context, uint32_t ggttInvalidOffset) {
    if (!writeReg32Func)
        return;

    GEM_TRACE("gemBufferGGTTInvalidate: Gen12 Force-Flush Triggered offset=0x%X", ggttInvalidOffset);

    writeReg32Func(context, ggttInvalidOffset, 1);

    /* ยิงซ้ำเพื่อเสถียรภาพสถาปัตยกรรม (Double-Wall Sync) */
    OSSynchronizeIO();
}

/* Scratch page (gt/intel_ggtt.c setup_scratch_page + gen8_ggtt_clear_range):
 * cleared entries point at a scratch page (phys|PRESENT) instead of 0, so HW
 * prefetch past a freed buffer does not fault. Our free-region scan is
 * PTE-based (not i915's drm_mm), so it must treat the scratch PTE itself as
 * "free" — EXCEPT the scratch buffer's own GGTT slot, whose PTE has the same
 * value; allocating over that slot would alias two buffers onto one offset. */
static uint64_t gGemScratchPte = 0;
static uint32_t gGemScratchPage = 0xFFFFFFFFU; /* UINT32_MAX = none recorded */
static uint32_t gGemNextFitPage = 0;           /* 5.0.421 next-fit rover (0 = unset) */

void gemBufferSetScratchPte(uint64_t scratchPte) { gemBufferSetScratch(scratchPte, 0xFFFFFFFFU); }

void gemBufferSetScratch(uint64_t scratchPte, uint32_t scratchPage) {
    gGemScratchPte = scratchPte;
    gGemScratchPage = scratchPage;
}

uint32_t gemBufferFindFreeRegion(const uint32_t *gsmPtr, uint32_t gttTotal, uint32_t pages) {
    if (!gsmPtr || gttTotal <= 4 || pages == 0 || pages > gttTotal) {
        return 0;
    }

    const volatile uint64_t *gsm64 = (const volatile uint64_t *)gsmPtr;

    /* Skip page 0 (reserved for HW), leave 4 guard pages at end.
     * 5.0.422: clamp to the PPGTT identity window (256MB / 65536 pages).
     * The scan below only returns ranges ending at or below maxPages in
     * BOTH segments (seg0 ends at maxPages, seg1 ends at hint <= maxPages),
     * so startPage + pages <= maxPages <= GEM_PPGTT_WINDOW_PAGES always
     * holds — no allocation can land beyond what lrcMapBatchPages accepts. */
    uint32_t maxPages = gttTotal - 4;
    if (maxPages > GEM_PPGTT_WINDOW_PAGES)
        maxPages = GEM_PPGTT_WINDOW_PAGES;
    if (pages > maxPages)
        return 0; /* can never fit inside the window */

    /* 5.0.421 next-fit rover: resume scanning just past the last
     * allocation instead of page 1 every time, so a just-freed range is
     * not the first thing handed out again (stale-TLB distance). Starts
     * after the scanout/fbEnd zone (scratch page sits at fbEnd) and
     * wraps back to just past it — never page 0, never scanout. The
     * hint is advisory: a racy read/write costs one extra scan only. */
    uint32_t lowStart = 1;
    if (gGemScratchPage != 0xFFFFFFFFU && gGemScratchPage + 1 < maxPages)
        lowStart = gGemScratchPage + 1;
    /* Boot-FB guard: [0, 8 MiB) is the firmware boot framebuffer window the
     * display engine scans out from. Never hand those pages to GEM/rings. */
    if (lowStart < GEM_RESERVED_BOOT_FB_PAGES)
        lowStart = GEM_RESERVED_BOOT_FB_PAGES;
    uint32_t hint = gGemNextFitPage;
    if (hint < lowStart || hint >= maxPages)
        hint = lowStart;

    for (int seg = 0; seg < 2; seg++) {
        uint32_t segBegin = (seg == 0) ? hint : lowStart;
        uint32_t segEnd = (seg == 0) ? maxPages : hint;
        uint32_t consecutive = 0;
        uint32_t startPage = 0;
        for (uint32_t i = segBegin; i < segEnd; i++) {
            uint64_t pte = gsm64[i];
            bool isFree = (pte == 0) || (gGemScratchPte != 0 && pte == gGemScratchPte && i != gGemScratchPage);
            if (isFree) {
                if (consecutive == 0) {
                    startPage = i;
                }
                consecutive++;

                if (consecutive >= pages) {
                    uint32_t next = startPage + pages;
                    gGemNextFitPage = (next >= maxPages) ? lowStart : next;
                    return startPage;
                }
            } else {
                consecutive = 0;
            }
        }
    }

    gGemNextFitPage = lowStart;
    GEM_DEBUG("WARNING: no free GGTT region (%u entries, need %u)", maxPages, pages);
    return 0;
}

/* Scratch statics + setters moved above gemBufferFindFreeRegion(). */

uint32_t gemBufferUsedPages(const uint32_t *gsmPtr, uint32_t gttTotal) {
    if (!gsmPtr || gttTotal == 0)
        return 0;
    if (gttTotal > GEM_PPGTT_WINDOW_PAGES)
        gttTotal = GEM_PPGTT_WINDOW_PAGES;
    const volatile uint64_t *gsm64 = (const volatile uint64_t *)gsmPtr;
    uint32_t used = 0;
    for (uint32_t i = 0; i < gttTotal; i++) {
        uint64_t pte = gsm64[i];
        if (!(pte & GEM_PTE_PRESENT))
            continue;
        if (gGemScratchPte != 0 && pte == gGemScratchPte && i != gGemScratchPage)
            continue; /* freed slot parked on the scratch PTE */
        used++;
    }
    return used;
}

void gemBufferClearPTEs(uint32_t *gsmPtr, uint32_t startPage, uint32_t pages, uint32_t gttTotal) {
    if (!gsmPtr || pages == 0)
        return;

    /* Bounds clamp (textbook gen8_ggtt_clear_range WARNs + clamps num_entries
     * to ggtt_total_entries - first_entry). gttTotal==0 keeps the legacy
     * unbounded behavior for the gemBufferDestroy path, which passes 0. */
    if (gttTotal > 0) {
        if (startPage >= gttTotal)
            return;
        if (pages > gttTotal - startPage)
            pages = gttTotal - startPage;
    }

    volatile uint64_t *gsm64 = (volatile uint64_t *)gsmPtr;

    for (uint32_t i = 0; i < pages; i++) {
        gsm64[startPage + i] = gGemScratchPte;
    }

    /* บังคับเคลียร์กระแสข้อมูลฝั่งซีพียูหลังล้างค่าตาราง */
    OSSynchronizeIO();
}

/*
 * ─────────────────────────────────────────────
 *  Internal Helpers
 * ─────────────────────────────────────────────
 */

static bool gemBufferAllocPages(MyIntelGEMBuffer *buf) {
    if (!buf || buf->size == 0)
        return false;

    /*
     * IOMallocAligned — physically contiguous, page-aligned
     *
     * alignment = GEM_PAGE_SIZE (4KB) physical pages
     * aligned GGTT page boundary
     *
     * : IOMallocAligned kext
     * memory leak user space
     */
    buf->cpuAddr = IOMallocAligned(buf->size, GEM_PAGE_SIZE);
    if (!buf->cpuAddr) {
        GEM_DEBUG("ERROR: IOMallocAligned failed (size=%u)", buf->size);
        return false;
    }

    /* Zero-initialize */
    bzero(buf->cpuAddr, buf->size);

    /* Resolve per-page physical addresses */
    if (!gemBufferResolvePages(buf)) {
        GEM_DEBUG("ERROR: gemBufferResolvePages failed");
        IOFreeAligned(buf->cpuAddr, buf->size);
        buf->cpuAddr = NULL;
        return false;
    }

    GEM_TRACE("gemBufferAllocPages: cpu=%p phys=0x%llX size=%u", buf->cpuAddr, buf->physAddr, buf->size);
    return true;
}

static void gemBufferFreePages(MyIntelGEMBuffer *buf) {
    if (!buf || !buf->cpuAddr)
        return;

    if (buf->pagesPhys) {
        IOFree(buf->pagesPhys, buf->pages * sizeof(uint64_t));
        buf->pagesPhys = NULL;
    }

    IOFreeAligned(buf->cpuAddr, buf->size);
    buf->cpuAddr = NULL;
    buf->physAddr = 0;
}

/*
 * ─────────────────────────────────────────────
 *  Physical Address Resolution
 * ─────────────────────────────────────────────
 *
 *  macOS kext: IOMallocAligned returns kernel virtual address.
 *  physical address IOMemoryDescriptor
 *
 *  IOMallocAligned is NOT guaranteed to return physically contiguous
 *  pages, so each page is resolved individually and stored in
 *  buf->pagesPhys[]. PTE mapping MUST use these per-page addresses —
 *  never physAddr + i*PAGE.
 *
 *  per page:
 *    1. IOMemoryDescriptor::withAddress(kernel_task) — wrap VA
 *    2. IOMemoryDescriptor::prepare() — resolve pages
 *    3. IOMemoryDescriptor::getPhysicalSegment() — get PA
 *    4. IOMemoryDescriptor::complete() — release
 */

static bool gemBufferResolvePages(MyIntelGEMBuffer *buf) {
    if (!buf || !buf->cpuAddr || buf->pages == 0)
        return false;

    buf->pagesPhys = (uint64_t *)IOMalloc(buf->pages * sizeof(uint64_t));
    if (!buf->pagesPhys) {
        GEM_DEBUG("ERROR: pagesPhys alloc failed (%u pages)", buf->pages);
        return false;
    }

    mach_vm_address_t va = reinterpret_cast<mach_vm_address_t>(buf->cpuAddr);

    for (uint32_t i = 0; i < buf->pages; i++) {
        IOMemoryDescriptor *desc =
            IOMemoryDescriptor::withAddress((void *)(va + (i * GEM_PAGE_SIZE)), GEM_PAGE_SIZE, kIODirectionInOut);
        if (!desc) {
            GEM_DEBUG("ERROR: IOMemoryDescriptor::withAddress failed (page %u)", i);
            IOFree(buf->pagesPhys, buf->pages * sizeof(uint64_t));
            buf->pagesPhys = NULL;
            return false;
        }

        IOReturn ret = desc->prepare(kIODirectionInOut);
        if (ret != kIOReturnSuccess) {
            GEM_DEBUG("ERROR: prepare() failed (page %u, 0x%X)", i, ret);
            desc->release();
            IOFree(buf->pagesPhys, buf->pages * sizeof(uint64_t));
            buf->pagesPhys = NULL;
            return false;
        }

        IOByteCount offset = 0;
        uint64_t physAddr = desc->getPhysicalSegment(offset, NULL, kIODirectionInOut);
        if (physAddr == 0) {
            GEM_DEBUG("ERROR: getPhysicalSegment returned 0 (page %u)", i);
            desc->complete(kIODirectionInOut);
            desc->release();
            IOFree(buf->pagesPhys, buf->pages * sizeof(uint64_t));
            buf->pagesPhys = NULL;
            return false;
        }

        desc->complete(kIODirectionInOut);
        desc->release();

        buf->pagesPhys[i] = physAddr;
    }

    /* physAddr kept as page 0 address (for compat/logging) */
    buf->physAddr = buf->pagesPhys[0];

    GEM_TRACE("gemBufferResolvePages: %u pages resolved (phys0=0x%llX)", buf->pages, buf->physAddr);
    return true;
}
