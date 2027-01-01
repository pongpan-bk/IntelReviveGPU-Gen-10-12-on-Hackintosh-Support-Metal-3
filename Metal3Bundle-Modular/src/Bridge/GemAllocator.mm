// ============================================================================
// Bridge/GemAllocator.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
- (BOOL)allocateDedicatedGemLength:(NSUInteger)length handle:(uint64_t *)handle ggtt:(uint64_t *)ggtt cpu:(void **)cpu {
    if (!length || !handle || !ggtt || !cpu) return NO;
    if (![self ensureGEMConnection] || !_connection) return NO;
    uint64_t inScalar[2] = { (uint64_t)length, 0 };
    uint64_t outScalar[2] = { 0, 0 };
    uint32_t outCount = 2;
    kern_return_t kr = IOConnectCallScalarMethod(_connection, 0 /* AllocGEM */, inScalar, 2, outScalar, &outCount);
    if (kr != KERN_SUCCESS || outScalar[0] == 0) {
        fprintf(stderr, "[MyIntelGPUMTLDevice] allocateDedicatedGemLength(%lu): AllocGEM kr=0x%x\n",
                (unsigned long)length, kr);
        return NO;
    }
    const uint64_t h = outScalar[0];
    const uint64_t tag = 0x4d5947454d544147ULL ^ h ^ (uint64_t)mach_absolute_time();
    mach_vm_address_t mappedAddr = 0;
    BOOL foundSlot = NO;
    /* Hold gMyIntelSurfCacheLock while probing so a concurrent sel-27 cmd=2
     * swap-remove cannot shift fBuffers[] slots mid-probe. fBufferCount <= 16
     * (kMaxClientBuffers), so slots >= 16 fail IOConnectMapMemory harmlessly. */
    pthread_mutex_lock(&gMyIntelSurfCacheLock);
    for (uint32_t slot = 0; slot < 64; ++slot) {
        mach_vm_address_t candAddr = 0;
        mach_vm_size_t candSize = 0;
        kern_return_t mkr = IOConnectMapMemory(_connection, MYINTEL_GEM_MAP_BASE + slot,
                                               mach_task_self(), &candAddr, &candSize, kIOMapAnywhere);
        if (mkr != KERN_SUCCESS || !candAddr || candSize < 8) continue;
        uint64_t saved = *(volatile uint64_t *)(uintptr_t)candAddr;
        *(volatile uint64_t *)(uintptr_t)candAddr = tag;
        myintel_clflush_range((void *)(uintptr_t)candAddr, 64);
        uint64_t rIn[2] = { h, 0 };
        uint64_t rOut[1] = { 0 };
        uint32_t rCnt = 1;
        kern_return_t rkr = IOConnectCallScalarMethod(_connection, 4 /* ReadGEM */, rIn, 2, rOut, &rCnt);
        *(volatile uint64_t *)(uintptr_t)candAddr = saved;
        myintel_clflush_range((void *)(uintptr_t)candAddr, 64);
        if (rkr == KERN_SUCCESS && rOut[0] == tag) {
            mappedAddr = candAddr;   /* KEEP this mapping: it is the new GEM's CPU pointer */
            foundSlot = YES;
            break;
        }
        /* Unmap ONLY this fresh candidate mapping, and never an address that
         * belongs to a live pool slab or dedicated buffer on this device. */
        BOOL aliasedLive = (candAddr == (mach_vm_address_t)_rcsProofCpu) ||
                           (candAddr == (mach_vm_address_t)_rcs3DCpu) ||
                           (sNarrowScratch && candAddr == (mach_vm_address_t)[sNarrowScratch contents]);
        if (_gemSlabPool) {
            MyIntelGemSlabPool *pool = (MyIntelGemSlabPool *)_gemSlabPool;
            /* pool->lock is already held by the slab creator (or pool is idle);
             * reading slab CPU pointers is safe under gMyIntelSurfCacheLock. */
            for (int i = 0; i < pool->count; ++i) {
                if (pool->slabs[i].active && candAddr == (mach_vm_address_t)pool->slabs[i].cpu)
                    aliasedLive = YES;
            }
        }
        if (!aliasedLive)
            IOConnectUnmapMemory(_connection, MYINTEL_GEM_MAP_BASE + slot, mach_task_self(), candAddr);
    }
    pthread_mutex_unlock(&gMyIntelSurfCacheLock);
    if (!foundSlot) {
        fprintf(stderr, "[MyIntelGPUMTLDevice] allocateDedicatedGemLength: failed to locate GEM map slot for handle=0x%llx\n", h);
        return NO;
    }
    *handle = h;
    uint64_t gIn[1] = { h }, gOut[1] = { 0 }; uint32_t gCnt = 1;
    /* MapGTT real offset */
    if (IOConnectCallScalarMethod(_connection, 1, gIn, 1, gOut, &gCnt) == KERN_SUCCESS && gCnt >= 1) *ggtt = gOut[0]; else *ggtt = outScalar[1];
    *cpu = (void *)(uintptr_t)mappedAddr;
    return YES;
}

- (MyIntelGemSlabPool *)myintelGemSlabPoolCreateIfNeeded {
    @synchronized (self) {
        if (_gemSlabPool) return (MyIntelGemSlabPool *)_gemSlabPool;
        MyIntelGemSlabPool *pool = (MyIntelGemSlabPool *)calloc(1, sizeof(MyIntelGemSlabPool));
        if (!pool) return NULL;
        pthread_mutex_init(&pool->lock, NULL);
        pool->count = 0;
        _gemSlabPool = (void *)pool;
        return pool;
    }
}

- (uint64_t)myintelGemSlabSizeForHandle:(uint64_t)handle {
    if (!handle || !_gemSlabPool) return 0;
    MyIntelGemSlabPool *pool = (MyIntelGemSlabPool *)_gemSlabPool;
    uint64_t sz = 0;
    pthread_mutex_lock(&pool->lock);
    for (int i = 0; i < pool->count; ++i) {
        if (pool->slabs[i].active && pool->slabs[i].handle == handle) {
            sz = pool->slabs[i].size;
            break;
        }
    }
    pthread_mutex_unlock(&pool->lock);
    return sz;
}

/* Slab sub-allocation over _connection: hands out 4KB-aligned slices of at most
 * MYINTEL_GEM_SLAB_MAX kernel GEM objects so thousands of Metal buffers and
 * GEM-backed textures fit in a handful of fBuffers[] entries. Returns the slab's
 * kernel handle in *handle (owned by _connection), slabGgtt+subOff in *ggtt,
 * slabCpu+subOff in *cpu and the slab-relative byte offset in *subOffset. */
- (BOOL)allocateGemLength:(NSUInteger)length handle:(uint64_t *)handle ggtt:(uint64_t *)ggtt cpu:(void **)cpu subOffset:(uint64_t *)subOffset {
    if (!length || !handle || !ggtt || !cpu) return NO;
    if (length > (NSUInteger)MYINTEL_GEM_MAX_BYTES || length > (NSUIntegerMax - 4095u)) return NO;
    if (![self ensureGEMConnection] || !_connection) return NO;
    const uint64_t alignLen = ((uint64_t)length + 4095ULL) & ~4095ULL;
    MyIntelGemSlabPool *pool = [self myintelGemSlabPoolCreateIfNeeded];
    if (!pool) return NO;

    pthread_mutex_lock(&pool->lock);
    for (int i = 0; i < pool->count; ++i) {
        MyIntelGemSlabEntry *s = &pool->slabs[i];
        if (!s->active || !s->cpu || !s->ggtt) continue;
        uint64_t off = (s->bump + 4095ULL) & ~4095ULL;
        if (off <= s->size && alignLen <= s->size - off) {
            s->bump = off + alignLen;
            *handle = s->handle;
            *ggtt = s->ggtt + off;
            *cpu = (void *)(s->cpu + off);
            if (subOffset) *subOffset = off;
            pthread_mutex_unlock(&pool->lock);
            return YES;
        }
    }
    const int slabMax = myintel_gem_slab_max_for_process();
    if (pool->count >= slabMax) {
        pthread_mutex_unlock(&pool->lock);
        if (myintel_mtl_verbose())
            fprintf(stderr, "[MyIntelGPUMTLDevice] GEM slab pool full (count=%d max=%d, ws=%d) -> CPU fallback\n",
                    pool->count, slabMax, (int)myintel_is_windowserver_process());
        return NO;   /* pool full -> caller uses its CPU backing fallback */
    }
    const uint64_t slabMin = myintel_gem_slab_min_for_process();
    uint64_t slabSize = alignLen > slabMin ? alignLen : slabMin;
    slabSize = (slabSize + 4095ULL) & ~4095ULL;
    uint64_t h = 0, g = 0;
    void *c = NULL;
    if (![self allocateDedicatedGemLength:(NSUInteger)slabSize handle:&h ggtt:&g cpu:&c] || !h || !c || !g) {
        pthread_mutex_unlock(&pool->lock);
        /* Soft fallback: never abort/crash (critical for WindowServer when 256MB window is tight). */
        fprintf(stderr, "[MyIntelGPUMTLDevice] GEM slab alloc failed (size=%llu ws=%d) -> CPU fallback\n",
                (unsigned long long)slabSize, (int)myintel_is_windowserver_process());
        return NO;
    }
    memset(c, 0, (size_t)slabSize);
    myintel_clflush_range(c, (size_t)slabSize);
    const int idx = pool->count++;
    pool->slabs[idx].handle = h;
    pool->slabs[idx].ggtt = g;
    pool->slabs[idx].size = slabSize;
    pool->slabs[idx].bump = alignLen;
    pool->slabs[idx].cpu = (uint8_t *)c;
    pool->slabs[idx].active = YES;
    *handle = h;
    *ggtt = g;              /* slabGgtt + 0 */
    *cpu = c;
    if (subOffset) *subOffset = 0;
    pthread_mutex_unlock(&pool->lock);
    if (myintel_mtl_verbose())
        fprintf(stderr, "[MyIntelGPUMTLDevice] GEM slab #%d allocated size=%llu ggtt=0x%llx handle=0x%llx\n",
                idx, (unsigned long long)slabSize, (unsigned long long)g, (unsigned long long)h);
    return YES;
}

- (BOOL)allocateGemLength:(NSUInteger)length handle:(uint64_t *)handle ggtt:(uint64_t *)ggtt cpu:(void **)cpu {
    return [self allocateGemLength:length handle:handle ggtt:ggtt cpu:cpu subOffset:NULL];
}

/* Real RCS0 work for a draw.
 *
 * Selector 3 (SubmitR) stages a genuine render batch in the client's GEM
 * buffer and kicks it through the RCS execlists ring: MI_STORE_QWORD_IMM writes
 * the tag to ggtt+0x100, MI_LOAD_REGISTER_IMM loads CS_GPR0, MI_STORE_REGISTER_MEM
 * stores it to ggtt+0x108, then BB_END. The kernel waits for the fence store
 * before returning, and selector 4 reads the tag back through the kernel
 * (clflush included), so a non-zero return means the render engine fetched AND
 * executed the batch - the same proof gem_test uses.
 *
 * This is engine execution, not rasterization: the Gen12 3D pipeline that
 * would turn a triangle into pixels is a separate bring-up (tools/myintel_rcs3d).
 * The pixels of a layer are written by the BCS blitter; this batch is what makes
 * RCS0 advance for the draw. */
