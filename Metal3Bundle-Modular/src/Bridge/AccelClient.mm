// ============================================================================
// Bridge/AccelClient.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// MODULE: Userspace bridge to MyIntelGPU/MyIntelAccel kexts. IOConnect scalar
//         selectors (27 surface map, 28 BCS telemetry), GEM slab pool types,
//         BCS0 submit/completion snapshot+drain, IOSurface map cache, clflush
//         cache maintenance and CPU copy fallback. GEM alloc/open lives in
//         GemAllocator.mm (+ -ensureGEMConnection in DeviceLifecycle.mm);
//         RCS0/3D ring submission lives in Rcs3DSubmit.mm.
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================

/* x86 cacheline writeback: GEM objects are plain cacheable DRAM, so the BCS
 * (which snoops memory without flushing the core caches) cannot rely on the
 * client having flushed. The kernel-side engines in this project were always
 * fed via kernel clflush+mfence (WriteGEM/ReadGEM selectors); the plugin must
 * do the same for its contents ranges or the copy reads stale memory. */

/* Selector 28 telemetry: [0] submitted, [1] completed, [5] pending,
 * [6] ring drained (completeSeq).
 *
 * The two BCS counters do NOT share an origin: `submitted` counts every batch
 * the ring ever took, `completed` counts the pool fences that actually
 * retired, and batches submitted before the fence buffer existed are never
 * retired. Measured live on this machine: submitted - completed == 8, constant,
 * while each new batch still retires exactly one fence. So
 * "completed >= submitted" is NEVER true even when the ring is idle -- waiting
 * for it burns the whole timeout every single frame.
 *
 * Only RELATIVE progress is meaningful:
 *   - completed advanced by the number of batches we queued after the
 *     snapshot (each of our fences retired), and
 *   - the outstanding set (submitted - completed) did not grow past the value
 *     seen at the snapshot -- i.e. nothing submitted before us is still in
 *     flight -- or the ring reported a full drain (HW head reached our tail)
 *     after the snapshot.
 * pending == 0 is kept as "nothing queued behind us". No condition can be
 * satisfied while one of our batches is still outstanding. */
typedef struct {
    uint64_t sub, comp, drained;
    int64_t  outstanding;   /* sub - comp at snapshot time (permanent gap included) */
    BOOL     valid;
} myintel_bcs_snap;

static inline BOOL myintel_bcs_read(io_connect_t conn, uint64_t tel[7]) {
    uint32_t cnt = 7;
    if (!conn) return NO;
    if (IOConnectCallScalarMethod(conn, 28, NULL, 0, tel, &cnt) != KERN_SUCCESS) return NO;
    return cnt >= 7;
}

static inline myintel_bcs_snap myintel_bcs_snapshot(io_connect_t conn) {
    myintel_bcs_snap s = { 0, 0, 0, 0, NO };
    uint64_t tel[7] = { 0 };
    if (!myintel_bcs_read(conn, tel)) return s;
    s.sub = tel[0];
    s.comp = tel[1];
    s.drained = tel[6];
    s.outstanding = (int64_t)(tel[0] - tel[1]);
    s.valid = YES;
    return s;
}

/* Has the work queued after `snap` (n batches) provably retired on the HW? */
static inline BOOL myintel_bcs_quiesced(io_connect_t conn, myintel_bcs_snap snap, uint64_t n) {
    if (!snap.valid) return NO;
    uint64_t tel[7] = { 0 };
    if (!myintel_bcs_read(conn, tel)) return NO;
    if (tel[5] != 0) return NO;                       /* pending queue not empty */
    if (tel[1] - snap.comp < n) return NO;            /* one of our fences has not retired */
    if ((int64_t)(tel[0] - tel[1]) <= snap.outstanding) return YES;
    return tel[6] > snap.drained;                     /* ring drained past our tail */
}

/* Polling with exponential backoff for BCS retirement. */
static inline BOOL myintel_drain_bcs_spins(io_connect_t conn, int spins) {
    const myintel_bcs_snap snap = myintel_bcs_snapshot(conn);
    if (!snap.valid) return NO;
    int sleepTime = 5;
    for (int w = 0; w < spins; ++w) {
        if (myintel_bcs_quiesced(conn, snap, 0)) return YES;
        usleep(sleepTime);
        if (sleepTime < 50) sleepTime += 15;
    }
    return NO;
}
static inline BOOL myintel_drain_bcs_1to1(io_connect_t conn) {
    return myintel_drain_bcs_spins(conn, 8000);
}

/* Batches this process submitted and has not yet seen retire. When it is 0
 * there is nothing in flight that a GGTT unmap could fault, so the drain spin
 * (which costs ~10 ms per new surface) is skipped. */
static volatile int gMyIntelInflightBcs = 0;

/* Every selector-27 cmd=2 (unmap) must be preceded by a BCS idle wait: the
 * kernel unpins the surface's GGTT range and completes its memory descriptor
 * there, so a batch still walking that range would fault. */
static inline void myintel_surf_unmap_wait_bcs(io_connect_t conn) {
    if (!conn) return;
    if (__sync_fetch_and_add(&gMyIntelInflightBcs, 0) == 0) return;   /* nothing in flight */
    if (!myintel_drain_bcs_1to1(conn))
        fprintf(stderr, "[MyIntelGPU] surf-unmap: BCS still busy after drain, unbinding anyway\n");
}

static int myintel_has_clflushopt(void) {
    static int cached = -1;
    if (cached >= 0) return cached;
    unsigned int eax = 7, ebx = 0, ecx = 0, edx = 0;
    /* ecx is an INPUT here (subleaf 0): "=c" alone lets the compiler drop the
     * zero and CPUID then answers for whatever subleaf was left in ecx. */
    __asm__ __volatile__("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    cached = (int)((ebx >> 23) & 1u);   /* leaf 7 EBX bit 23 = CLFLUSHOPT */
    return cached;
}

static inline void myintel_clflush_range(void *base, size_t len) {
    if (!base || !len) return;
    char *p = (char *)((uintptr_t)base & ~(uintptr_t)63);
    char *end = (char *)base + len;
    /* Use CLFLUSHOPT + SFENCE to improve performance over serial CLFLUSH. */
    for (; p < end; p += 64)
        __asm__ __volatile__(".byte 0x66, 0x0f, 0xae, 0x3f" : : "D"(p) : "memory");
    __builtin_ia32_sfence();
}

/* Solid-colour source surface for narrow rect fills. The BCS fill ABI is a
 * byte range, so a rect narrower than a row cannot be one XY_COLOR_BLT; it is
 * drawn as one XY_SRC_COPY_BLT from this scratch surface, which the BCS fills
 * with the colour first (same ring, in order -- no CPU write races the blitter
 * reading it). Cached per connection because a GEM handle only means something
 * inside the client that allocated it. */
static id<MTLBuffer> sNarrowScratch = nil;
static NSUInteger   sNarrowScratchLen = 0;
static io_connect_t sNarrowScratchConn = 0;
static uint32_t     sNarrowScratchColor = 0;
static BOOL         sNarrowScratchHasColor = NO;
static NSUInteger   sNarrowScratchFilled = 0;   /* bytes provably holding that colour */

static id<MTLBuffer> myintel_narrow_scratch(MyIntelGPUMTLDevice *dev, io_connect_t conn,
                                           NSUInteger bytes, BOOL *fresh) {
    if (fresh) *fresh = NO;
    if (!dev || !conn || !bytes) return nil;
    if (sNarrowScratch && sNarrowScratchConn == conn && sNarrowScratchLen >= bytes)
        return sNarrowScratch;
    const NSUInteger aligned = (bytes + 4095u) & ~(NSUInteger)4095u;
    /* Dedicated GEM (subOff == 0): narrow-fill sel-26 scratch fill writes from
     * byte 0 and sel-25 reads (srcX=0, srcY=0) relative to this GEM's base. */
    uint64_t shHandle = 0, shGgtt = 0;
    void *shCpu = NULL;
    if (![dev allocateDedicatedGemLength:aligned handle:&shHandle ggtt:&shGgtt cpu:&shCpu] ||
        !shHandle || !shCpu) return nil;
    id<MTLBuffer> b = [[MyIntelGPUMTLBuffer alloc] initWithLength:aligned
                                                        contents:shCpu
                                                      gpuAddress:shGgtt
                                                       gemHandle:shHandle
                                                          device:dev
                                                         options:0];
    if (!b) return nil;
    sNarrowScratch = b;
    sNarrowScratchLen = [b length];
    sNarrowScratchConn = conn;
    sNarrowScratchColor = 0;
    sNarrowScratchHasColor = NO;
    sNarrowScratchFilled = 0;
    /* Drop any dirty CPU line for the range before the blitter writes it: a
     * later eviction of a stale line would undo the GPU fill. */
    myintel_clflush_range([b contents], [b length]);
    if (fresh) *fresh = YES;
    return b;
}

/* CPU fallback for one blit op, used when the BCS pool is exhausted (the
 * commit path drains once and then refuses to re-submit). A rect op walks its
 * rows with each surface's own pitch; a flat op is one contiguous run. The
 * destination range is written back before returning, because the BCS (and any
 * later reader) snoops DRAM without the core caches.
 * The base pointers are the ones the op resolved: permanent GEM mappings, or
 * the IOSurface base (not locked here -- commit has no reference to the owning
 * texture; the existing flush path touches the same addresses). */
static BOOL myintel_cpu_copy_op(MyIntelGPUMTLBlitCopyOp *op) {
    if (!op || !op.srcContents || !op.dstContents || !op.size) return NO;
    const uint8_t *sp = (const uint8_t *)op.srcContents + op.srcOffset;
    uint8_t *dp = (uint8_t *)op.dstContents + op.dstOffset;
    if (op.rectW && op.rectH && op.srcPitch && op.dstPitch) {
        uint64_t pixels = (uint64_t)op.rectW * op.rectH;
        if (pixels == 0 || op.size % pixels != 0) return NO;
        NSUInteger bpp = (NSUInteger)(op.size / pixels);
        if (bpp == 0 || bpp > 16) return NO;
        const NSUInteger rowBytes = MIN((NSUInteger)op.rectW * bpp, MIN(op.srcPitch, op.dstPitch));
        if (!rowBytes) return NO;
        for (uint32_t y = 0; y < op.rectH; ++y) {
            memcpy(dp + (NSUInteger)y * op.dstPitch, sp + (NSUInteger)y * op.srcPitch, rowBytes);
        }
        myintel_clflush_range(dp, (NSUInteger)(op.rectH - 1) * op.dstPitch + rowBytes);
    } else {
        memcpy(dp, sp, op.size);
        myintel_clflush_range(dp, op.size);
    }
    return YES;
}

#ifndef MYINTEL_GEM_MAP_BASE
#define MYINTEL_GEM_MAP_BASE 0x200u
#endif

#include <pthread.h>

/* GEM slab sub-allocation pool on the device's single _connection.
 * kMaxClientBuffers is 16 per connection (MyIntelGPUClient.hpp) and sel 0/27
 * never free a slot until connection close, so we allocate bounded slabs
 * plus 1 dedicated _rcsProof + 1 dedicated narrow scratch, leaving room for
 * sel-27 IOSurface maps (kernel also caps fBufferCount at 16).
 *
 * 5.0.470 VRAM budget (256MB PPGTT window shared across clients):
 *   - WindowServer: SLAB_MIN=4MB, SLAB_MAX=8 (full perf / UI critical, 5.0.468 baseline)
 *   - other procs:  SLAB_MIN=1MB, SLAB_MAX=4 (conserve 256MB window)
 * Capacity bumped to 8 for WS ceiling. */
#define MYINTEL_GEM_SLAB_CAPACITY   8
#define MYINTEL_GEM_SLAB_MAX        MYINTEL_GEM_SLAB_CAPACITY /* array capacity */
#define MYINTEL_GEM_SLAB_MIN_BYTES  (4ULL * 1024ULL * 1024ULL) /* WindowServer default */
#define MYINTEL_GEM_SLAB_MIN_BYTES_SMALL (1ULL * 1024ULL * 1024ULL)
#define MYINTEL_GEM_MAX_BYTES       (64ULL * 1024ULL * 1024ULL)

static inline BOOL myintel_is_windowserver_process(void) {
    const char *pn = getprogname();
    if (pn && strcmp(pn, "WindowServer") == 0) return YES;
    NSString *proc = [[NSProcessInfo processInfo] processName];
    return (proc && [proc isEqualToString:@"WindowServer"]);
}
static inline int myintel_gem_slab_max_for_process(void) {
    /* WindowServer: full perf (5.0.468 baseline = 8 slots). Others: smaller pool to preserve 256MB PPGTT window. */
    return myintel_is_windowserver_process() ? 8 : 4;
}
static inline uint64_t myintel_gem_slab_min_for_process(void) {
    return myintel_is_windowserver_process() ? MYINTEL_GEM_SLAB_MIN_BYTES : MYINTEL_GEM_SLAB_MIN_BYTES_SMALL;
}
typedef struct {
    uint64_t handle;
    uint64_t ggtt;
    uint64_t size;
    uint64_t bump;
    uint8_t *cpu;
    BOOL active;
} MyIntelGemSlabEntry;
typedef struct {
    pthread_mutex_t lock;
    int count;
    MyIntelGemSlabEntry slabs[MYINTEL_GEM_SLAB_MAX];
} MyIntelGemSlabPool;

typedef struct {
    io_connect_t conn;
    uint32_t sid;
    uintptr_t rawBase;
    uint64_t handle;
    NSUInteger size;
    uint32_t pageOffset;
    /* GGTT address of this surface (selector 27 out[1] = ggttOffset + pageOffset).
     * The kernel already returns it; the 3D path is the consumer that needs it
     * (a RENDER_SURFACE_STATE can only name the buffer by its GGTT address). */
    uint64_t ggtt;
    uint64_t pitch;
    uint64_t lastTick;
    BOOL active;
    IOSurfaceRef surface; // CFRetained; kept alive while cache entry is active
} MyIntelSurfMapCacheEntry;

static pthread_mutex_t gMyIntelSurfCacheLock = PTHREAD_MUTEX_INITIALIZER;
static MyIntelSurfMapCacheEntry gMyIntelSurfCache[6];
static uint64_t gMyIntelSurfCacheTick = 0;

/* Drop every cache entry for `sid` (no kernel call). Caller holds the lock.
 * An entry must never stay active for a surface that is no longer bound: a
 * later lookup would hand out a stale handle/GGTT. */
static void myintel_surf_cache_invalidate_sid_locked(uint32_t sid) {
    for (int i = 0; i < 6; ++i) {
        if (gMyIntelSurfCache[i].active && gMyIntelSurfCache[i].sid == sid) {
            if (gMyIntelSurfCache[i].surface) {
                CFRelease(gMyIntelSurfCache[i].surface);
                gMyIntelSurfCache[i].surface = NULL;
            }
            gMyIntelSurfCache[i].active = NO;
        }
    }
}

static void myintel_surf_cache_unmap_sid(io_connect_t conn, uint32_t sid) {
    if (!sid) return;
    pthread_mutex_lock(&gMyIntelSurfCacheLock);
    for (int i = 0; i < 6; ++i) {
        if (gMyIntelSurfCache[i].active && gMyIntelSurfCache[i].sid == sid) {
            io_connect_t c = conn ? conn : gMyIntelSurfCache[i].conn;
            /* Wait for the BCS to go idle BEFORE the unmap (selector 27 cmd=2).
             * Doing this inside the lock per-entry avoids the race where another
             * thread's cache modification occurs between the outer wait and the lock.
             * The drain takes no lock of its own, so waiting under the cache lock
             * cannot deadlock, and the spin is bounded. */
            myintel_surf_unmap_wait_bcs(c);
            if (c && c != conn) myintel_surf_unmap_wait_bcs(c);
            if (c) {
                uint64_t inU[5] = { 2 /* unmap */, (uint64_t)sid, 0, 0, 0 };
                uint64_t outU[6] = { 0 };
                uint32_t outCnt = 6;
                kern_return_t ukr = IOConnectCallScalarMethod(c, 27, inU, 5, outU, &outCnt);
                if (ukr != KERN_SUCCESS)
                    fprintf(stderr, "[MyIntelGPU] surf-unmap sid=%u kr=0x%x (entry invalidated anyway)\n",
                            sid, ukr);
            }
            /* Release the IOSurface reference held by this cache entry so the
             * surface can be freed if no other references remain. */
            if (gMyIntelSurfCache[i].surface) {
                CFRelease(gMyIntelSurfCache[i].surface);
                gMyIntelSurfCache[i].surface = NULL;
            }
            /* Invalidate even when the kernel-side unmap failed: keeping the
             * entry active would hand out a handle that is no longer trusted. */
            gMyIntelSurfCache[i].active = NO;
        }
    }
    pthread_mutex_unlock(&gMyIntelSurfCacheLock);
}

static BOOL myintel_surf_cache_lookup_or_map(io_connect_t conn, uint32_t sid, uint8_t *rawBase,
                                             NSUInteger allocSize, NSUInteger rowPitch,
                                             IOSurfaceRef surface,
                                             uint64_t *outHandle, NSUInteger *outSize, uint32_t *outPageOff,
                                             uint64_t *outGgtt) {
    if (!conn || !sid || !rawBase || !allocSize || !rowPitch) return NO;
    if (outGgtt) *outGgtt = 0;
    pthread_mutex_lock(&gMyIntelSurfCacheLock);
    for (int i = 0; i < 6; ++i) {
        if (gMyIntelSurfCache[i].active &&
            gMyIntelSurfCache[i].conn == conn &&
            gMyIntelSurfCache[i].sid == sid &&
            gMyIntelSurfCache[i].rawBase == (uintptr_t)rawBase) {
            gMyIntelSurfCache[i].lastTick = ++gMyIntelSurfCacheTick;
            *outHandle = gMyIntelSurfCache[i].handle;
            *outSize = gMyIntelSurfCache[i].size;
            *outPageOff = gMyIntelSurfCache[i].pageOffset;
            if (outGgtt) *outGgtt = gMyIntelSurfCache[i].ggtt;
            pthread_mutex_unlock(&gMyIntelSurfCacheLock);
            return YES;
        }
    }
    int slot = -1;
    for (int i = 0; i < 6; ++i) {
        if (!gMyIntelSurfCache[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        slot = 0;
        for (int i = 1; i < 6; ++i) {
            if (gMyIntelSurfCache[i].lastTick < gMyIntelSurfCache[slot].lastTick) slot = i;
        }
        /* Evicting means unmapping: wait for the BCS first (the kernel unpins
         * the GGTT range there). The drain takes no lock of its own, so doing
         * it under the cache lock cannot deadlock; the spin is bounded. */
        myintel_surf_unmap_wait_bcs(gMyIntelSurfCache[slot].conn);
        /* Release the IOSurface reference held by the evicted slot, if any,
         * so the surface can be freed if no other references remain. */
        if (gMyIntelSurfCache[slot].surface) {
            CFRelease(gMyIntelSurfCache[slot].surface);
            gMyIntelSurfCache[slot].surface = NULL;
        }
        uint64_t inEv[5] = { 2 /* unmap */, (uint64_t)gMyIntelSurfCache[slot].sid, 0, 0, 0 };
        uint64_t outEv[6] = { 0 };
        uint32_t cntEv = 6;
        kern_return_t evkr = IOConnectCallScalarMethod(gMyIntelSurfCache[slot].conn, 27, inEv, 5, outEv, &cntEv);
        if (evkr != KERN_SUCCESS)
            fprintf(stderr, "[MyIntelGPU] surf-evict sid=%u kr=0x%x (entry invalidated anyway)\n",
                    gMyIntelSurfCache[slot].sid, evkr);
        gMyIntelSurfCache[slot].active = NO;   // invalid even if the unmap failed
    }
    /* The sid is (re)bound below, so every other entry for it is stale now. */
    myintel_surf_cache_invalidate_sid_locked(sid);
    const BOOL tmap = getenv("MYINTEL_TIMING") != NULL;
    const double tMiss0 = tmap ? myintel_sec_now() : 0.0;
    myintel_surf_unmap_wait_bcs(conn);
    uint64_t inClean[5] = { 2 /* unmap */, (uint64_t)sid, 0, 0, 0 };
    uint64_t outClean[6] = { 0 };
    uint32_t cntClean = 6;
    kern_return_t clkr = IOConnectCallScalarMethod(conn, 27, inClean, 5, outClean, &cntClean);
    if (clkr != KERN_SUCCESS)
        fprintf(stderr, "[MyIntelGPU] surf-remap sid=%u unmap kr=0x%x\n", sid, clkr);

    uint64_t inS[5] = { 1 /* map */, (uint64_t)sid, (uint64_t)(uintptr_t)rawBase,
                        (uint64_t)allocSize, (uint64_t)rowPitch };
    uint64_t outS[6] = { 0 };
    uint32_t outCountS = 6;
    kern_return_t kr = IOConnectCallScalarMethod(conn, 27, inS, 5, outS, &outCountS);
    if (kr == KERN_SUCCESS && outS[0] != 0 && outS[2] == (uint64_t)rowPitch && outS[4] >= (uint64_t)rowPitch) {
        gMyIntelSurfCache[slot].conn = conn;
        gMyIntelSurfCache[slot].sid = sid;
        gMyIntelSurfCache[slot].rawBase = (uintptr_t)rawBase;
        gMyIntelSurfCache[slot].handle = outS[0];
        gMyIntelSurfCache[slot].size = (NSUInteger)outS[4];
        gMyIntelSurfCache[slot].pageOffset = (uint32_t)outS[3];
        gMyIntelSurfCache[slot].ggtt = outS[1];
        gMyIntelSurfCache[slot].pitch = outS[2];
        gMyIntelSurfCache[slot].lastTick = ++gMyIntelSurfCacheTick;
        gMyIntelSurfCache[slot].active = YES;
        /* Retain the IOSurface reference so the surface cannot be deallocated
         * while this cache entry is active. */
        if (surface) {
            gMyIntelSurfCache[slot].surface = (IOSurfaceRef)CFRetain(surface);
        } else {
            gMyIntelSurfCache[slot].surface = NULL;
        }
        if (tmap)
            fprintf(stderr, "[mtl-map] sid=%u miss: drain+map=%.3f ms handle=0x%llx size=%llu pageOff=%u\n",
                    sid, (myintel_sec_now() - tMiss0) * 1000.0,
                    (unsigned long long)outS[0], (unsigned long long)outS[4], (unsigned)outS[3]);
        *outHandle = outS[0];
        *outSize = (NSUInteger)outS[4];
        *outPageOff = (uint32_t)outS[3];
        if (outGgtt) *outGgtt = outS[1];
        pthread_mutex_unlock(&gMyIntelSurfCacheLock);
        return YES;
    }
    /* Failure path: release a binding we cannot use and leave nothing active,
     * so the next lookup re-maps instead of reusing this result. */
    if (kr == KERN_SUCCESS && outS[0] != 0) {
        uint64_t inF[5] = { 2 /* unmap */, (uint64_t)sid, 0, 0, 0 };
        uint64_t outF[6] = { 0 };
        uint32_t cntF = 6;
        IOConnectCallScalarMethod(conn, 27, inF, 5, outF, &cntF);
    }
    /* Clean up the surface retain we just added if the map failed */
    if (gMyIntelSurfCache[slot].surface) {
        CFRelease(gMyIntelSurfCache[slot].surface);
        gMyIntelSurfCache[slot].surface = NULL;
    }
    myintel_surf_cache_invalidate_sid_locked(sid);
    pthread_mutex_unlock(&gMyIntelSurfCacheLock);
    return NO;
}
